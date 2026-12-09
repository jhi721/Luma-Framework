#define GAME_DARK_SOULS_REMASTERED 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 0
// The passes drawn onto the post-tonemap canvas get their UNORM clamp back in place (see "PatchShaderBytecodeSync")
#define LUMA_PATCH_BYTECODE_SYNC 1
// SMAA ULTRA and RCAS after the tonemap, or RCAS alone after FXAA (see "RunPostTonemapAA"). Core registers SMAA's 6 passes from
// Luma_SMAA_impl.hlsl.
#define ENABLE_SMAA 1
#define ENABLE_RCAS 1
// SMAA's area texture without the U-shape smoothing (see Luma_SMAA_impl.hlsl)
#define SMAA_SMOOTH_U_SHAPES 0
// Makes "original_draw_dispatch_func" non-null: the tonemap or FXAA draw runs first, then SMAA or RCAS on its output
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// A "Super Resolution" choice next to DLSS, FSR and XeSS, drawn in process on any GPU, on the same inputs
#define ENABLE_LUMA_TAA 1

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\motion_vector_patch.h" // FSR's masks: "PatchPixelShaderReactive"
#include "..\..\Core\includes\patched_draws.h"       // FSR's masks: "OnCreateBlendState"

// Passes drawn onto the tonemap canvas (BGRA8 UNORM in vanilla, fp16 once upgraded), whose output the UNORM store clamped. Each has a
// single o0.xyzw output (from the shader library census).
// UI: 0x6024AB96 text, 0x64F62639 color; the library twins 0xB0850BF3, 0x5E93FEBC, 0x27305ACC. The textured UI 0x809881A3 and the
// Bink 0xBFAEA516 are replaced instead (UI_0x809881A3, Video_0xBFAEA516): they clamp in the shader and let the movie's AutoHDR through.
// FXAA 0xF0A2315D carries the HDR scene and is left unclamped.
const std::unordered_set<uint32_t> canvas_saturated_pixel_shaders = {0x6024AB96, 0x64F62639, 0xB0850BF3, 0x5E93FEBC, 0x27305ACC};
// The textured UI (also the movie's quad, with the Bink pass' target at t0) and the Bink YCbCr conversion
constexpr uint32_t TEXTURED_UI_HASH = 0x809881A3;
constexpr uint32_t VIDEO_HASH = 0xBFAEA516;
// The tonemap variants (Fil_HDR_*), all writing the gamma 2.2 canvas (FXAA's input in its mode), recorded on a deferred context
constexpr uint32_t TONEMAP_PBL_COLADJ_HASH = 0xF87B3349; // The live one: adapted luminance exposure, any operator, grade
constexpr uint32_t TONEMAP_PBL_HASH = 0xE964A312;        // Fixed exposure, Hable
constexpr uint32_t TONEMAP_MENU_HASH = 0x58B16D09;       // Hable from literals, no exposure
constexpr uint32_t TONEMAP_COLADJ_HASH = 0x1A35C7A1;     // No curve: a scene scale and the grade
constexpr uint32_t TONEMAP_PLAIN_HASH = 0x20021ED4;      // No curve: a scene scale
const ShaderHashesList shader_hashes_Tonemap = {.pixel_shaders = {TONEMAP_PBL_COLADJ_HASH, TONEMAP_PBL_HASH, TONEMAP_MENU_HASH, TONEMAP_COLADJ_HASH, TONEMAP_PLAIN_HASH}};
// TAA resolve: t0 the scene (R11G11B10), t2 the R24 depth, t3 the object motion vectors; RTV0 the resolved scene (as t0), RTV1 the
// motion blur's input. The TAA mode jitters the scene itself (the game's 8-slot table into the VS view-clip, unjittered by the resolve).
// Super Resolution and SMAA T2x run there only: they write their jitter into that table ("JitterTable") and draw the resolve with
// "DSR Resolve Bypass PS" ("DrawTAAResolve").
constexpr uint32_t TAA_RESOLVE_HASH = 0xBC8A0BAF;
// FXAA and Off modes' motion blur motion vector builder (R24 depth at t1), after the DoF chain, whatever the motion blur and DoF
// options: their post start
constexpr uint32_t MOTION_VECTOR_BUILDER_HASH = 0x8B1862D5;
// The DoF chain's first downsample (FXAA and Off modes with DoF on; in TAA mode right after the resolve)
constexpr uint32_t DOF_DOWNSAMPLE_HASH = 0xF8AA1A08;
// FXAA: t0 the tonemap's intermediate, RTV0 the canvas (RGB write mask)
constexpr uint32_t FXAA_HASH = 0xF0A2315D;
// The object motion vector draws: RTV0 R16G16_FLOAT at the scene's size, on the scene depth
const std::unordered_set<uint32_t> object_motion_vector_pixel_shaders = {0x33B5CE53, 0xC4F255A7};
// FSR's and Luma TAA's masks (FSR-Best-Practices FMSK): the particles (FRPG_SfxPBL, no motion vectors by design) write
// them from their blend into an extra target ("DrawWithReactiveMask"). Their sprites, point sprites, lines and
// tracers (embers, sparks, fire, smoke, magic): SimpleSprite, SimpleSprite_Depth, PointSprite, Line, Tracer. Not their Distortion
// and Blur passes, which redraw the scene behind them displaced (that scene's camera motion holds, and reactivity under every haze
// would drop its history, FMSK-5), nor the FLVER transparents (geometry over the geometry behind it: Saints Row The Third
// Remastered's rule).
const std::unordered_set<uint32_t> particle_pixel_shaders = {0x53286C0C, 0xCC3496EB, 0x70B7C265, 0x936074A2, 0x143702D6, 0x2786EC62, 0x621EFFC2, 0x2F881245, 0xFABF7A17, 0xE447EC00,
   0x26BCB8C2, 0xC6B15427, 0xD6ACD7F5, 0xD39B79FE, 0x705E7E67, 0xF499FD38, 0xC8D161E8, 0xAA955E7E, 0x5858DC03, 0x1624770B};
// The masks' render target slot, past the game's targets (the TAA resolve's two are the most seen). Every game blend state max blends
// it ("PatchedDraws::OnCreateBlendState"), whose motion vector slot, "UNUSED_TARGET_SLOT", is never bound.
constexpr uint32_t REACTIVE_SLOT = 6;
constexpr uint32_t UNUSED_TARGET_SLOT = 7;
// The reactive patches only read "target_slot" (the game's targets must be below it) and the input registers (below the position's)
constexpr MotionVectorPatch::Layout REACTIVE_LAYOUT = {.object_slot = 0, .current_position_register = 32, .previous_position_register = 32, .target_slot = REACTIVE_SLOT};
// The game's SSAO (MiniEngine): five consecutive dispatches on one deferred context, after the depth prepass and before the forward pass.
// The linearize and downsample (t0 the scene depth, R24_UNORM_X8; cb0 ZNear, ZFar), the AO at the 240- and
// 480-wide deinterleaved slices (cb0 the thickness and weight tables), the blur and upsample, and the final upsample (u0 the final AO,
// R8G8B8A8_UNORM at the scene's size, visibility in every channel, which the forward pass' materials read). The five share one dynamic cb0
// buffer, rewritten before each. XeGTAO replaces them at the last one (see "RunXeGTAO").
constexpr uint32_t SSAO_LINEARIZE_HASH = 0x04A339F6;
constexpr uint32_t SSAO_RENDER_HASH = 0x007919E2;
constexpr uint32_t SSAO_BLUR_UPSAMPLE_HASH = 0xDF512F10;
constexpr uint32_t SSAO_FINAL_UPSAMPLE_HASH = 0xB4DB25CF;
// XeGTAO's passes (Luma_DSR_XeGTAO.hlsl); the two denoisers differ only by "XE_GTAO_FINAL_APPLY"
constexpr uint32_t GTAO_PREFILTER_SHADER_HASH = CompileTimeStringHash("DSR XeGTAO Prefilter Depths CS");
constexpr uint32_t GTAO_MAIN_SHADER_HASH = CompileTimeStringHash("DSR XeGTAO Main Pass CS");
constexpr uint32_t GTAO_DENOISE_1_SHADER_HASH = CompileTimeStringHash("DSR XeGTAO Denoise Pass 1 CS");
constexpr uint32_t GTAO_DENOISE_2_SHADER_HASH = CompileTimeStringHash("DSR XeGTAO Denoise Pass 2 CS");
// GT-VBAO's visibility bitmask main pass instead of XeGTAO's horizons; prefilter, denoise and the knobs stay XeGTAO's
constexpr uint32_t GTVBAO_MAIN_SHADER_HASH = CompileTimeStringHash("DSR GT-VBAO Main Pass CS");

// User settings, persisted in the [Luma] config section (LoadConfigs)
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false;
static float g_rcas_sharpness = 0.f;
static bool g_gtao_enable = true;
static bool g_gtvbao_enable = false;
// Session-only (UIV-HUI-3)
static bool g_hide_ui = false;
#if DEVELOPMENT
static bool g_smaa_predication = true;
static int g_smaa_debug_view = 0;    // 0 off, 1 edges, 2 predication
static int g_mv_source = 0;          // The fill's output: 0 full, 1 camera only, 2 object only, 3 zero
static bool g_mv_debug_view = false; // Core's debug draw of the fill's output (in the game's TAA mode, also without T2x or the upscaler)
// FSR's and Luma TAA's masks (see "particle_pixel_shaders"), not saved, like the siblings'
static bool g_sr_reactive_enable = true;
static float g_sr_reactive_scale = 1.f;       // The particles' reactivity, scaled (AMD's default 1)
static float g_sr_reactive_threshold = 0.5f;  // Under it 0, over it 0.9 (Saints Row's and Bayonetta's 0.5, FMSK-10); 0: the scaled reactivity
static bool g_sr_reactive_debug_view = false; // Core's debug draw of the reactive mask
// XeGTAO's knobs, not saved. The powers are calibrated against the native SSAO, the rest is Saints Row: The Third
// Remastered's (the same native SSAO).
static float g_gtao_final_value_power = 1.5f;
static float g_gtvbao_final_value_power = 0.8f;
static float g_gtao_radius_override = 0.f; // > 0 overrides the shader's EFFECT_RADIUS
static int g_gtao_debug_view = 0;          // 0 off, 1 depth gradient, 2 normals, 3 AO x8, 4 edges
#else
constexpr bool g_smaa_predication = true;
constexpr int g_mv_source = 0;
constexpr bool g_mv_debug_view = false;
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 1.f;
constexpr float g_sr_reactive_threshold = 0.5f;
constexpr float g_gtao_final_value_power = 1.5f;
constexpr float g_gtvbao_final_value_power = 0.8f;
constexpr float g_gtao_radius_override = 0.f;
constexpr int g_gtao_debug_view = 0;
#endif
// SMAA's and XeGTAO's resources go after this many frames without them (MEM-11)
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;
// The upscalers' and T2x's inputs (motion vectors, device depth, split state, the upscaler's output) go after this many presents
// without either, as the command lists of a frame recorded across the present latch may still use them
constexpr uint32_t INPUTS_RELEASE_PRESENTS = 8;

// The game's TAA jitter table: 8 float4 {x, y, 0, 0} in the exe's ".rdata" (exe+0x12cccb0 on App ver.
// 1.03.1), one slot a frame into the VS view-clip, in pixels times 2 with y up. Super Resolution and SMAA T2x write one value into
// every slot at present, so the game's slot index doesn't matter; the vanilla values go back when neither runs and at unload. Present
// thread and DllMain only.
struct JitterTable
{
   // Halton (2, 3) minus 0.5, x one index ahead of y
   static constexpr std::array<float, 32> VANILLA = {0.f, -0.5f, 0.f, 0.f, -0.25f, -1.f / 6.f, 0.f, 0.f, 0.25f, 1.f / 6.f, 0.f, 0.f, -0.375f, -7.f / 18.f, 0.f, 0.f,
      0.125f, -1.f / 18.f, 0.f, 0.f, -0.125f, 5.f / 18.f, 0.f, 0.f, 0.375f, -5.f / 18.f, 0.f, 0.f, -0.4375f, 1.f / 18.f, 0.f, 0.f};

   float* table = nullptr; // Null until found
   bool searched = false;
   bool written = false;                           // Luma's values are in
   std::array<float, VANILLA.size()> vanilla = {}; // As found

   // Scans ".rdata" once for -0.5 at +4, then compares all 32 floats with the vanilla table (tolerance 1e-5, as the external
   // DarkSoulsDLAA mod does). ".data" follows ".rdata", so a match near its end still reads mapped memory.
   bool Find()
   {
      if (std::exchange(searched, true))
         return table != nullptr;
      for (std::byte* const match : System::ScanModuleForPattern({System::ANY, System::ANY, System::ANY, System::ANY, 0x00, 0x00, 0x00, 0xBF}, false, ".rdata"))
      {
         if (reinterpret_cast<uintptr_t>(match) % alignof(float) != 0)
            continue;
         std::array<float, VANILLA.size()> values;
         std::memcpy(values.data(), match, sizeof(values));
         if (std::ranges::equal(values, VANILLA, [](float found, float expected)
                { return Math::AlmostEqual(found, expected, 1e-5f); }))
         {
            table = reinterpret_cast<float*>(match);
            vanilla = values;
            break;
         }
      }
      if (!table)
      {
         reshade::log::message(reshade::log::level::warning, "[DSR] The game's jitter table wasn't found: Super Resolution and SMAA T2x stay off");
      }
      return table != nullptr;
   }

   // "jitter" in pixels, +y down (as applied), into every slot
   void Write(const std::array<float, 2>& jitter)
   {
      std::array<float, VANILLA.size()> values = vanilla;
      for (size_t slot = 0; slot < values.size(); slot += 4)
      {
         values[slot] = jitter[0] * 2.f;
         values[slot + 1] = jitter[1] * -2.f;
      }
      System::PatchMemory(table, values.data(), sizeof(values), System::PatchMemoryType::Data);
      written = true;
   }

   void Restore()
   {
      if (std::exchange(written, false))
      {
         System::PatchMemory(table, vanilla.data(), sizeof(vanilla), System::PatchMemoryType::Data);
      }
   }
};
static JitterTable g_jitter_table;

struct DarkSoulsRemasteredGameDeviceData final : public GameDeviceData
{
   // SMAA's resources, guarded with Core's SMAA intermediates: the tonemap records on deferred contexts, one may release them idle
   // while another draws
   std::shared_mutex smaa_mutex;
   // SMAA's and RCAS' input: a snapshot of their target (gamma 2.2). Edge detection reads it as stored, the neighborhood blend filters
   // it in linear light (Luma_SMAA_impl.hlsl).
   com_ptr<ID3D11Texture2D> smaa_input_texture;
   com_ptr<ID3D11ShaderResourceView> smaa_input_srv;
   // SMAA output, only with RCAS (its input). Without RCAS SMAA renders into the tonemap's target directly
   TextureViews smaa_output;
   // Predication: R16F edge-ness of the scene depth
   TextureViews smaa_predication;
   // The frames the chain last ran, and last ran RCAS after SMAA (through "smaa_output"), for "IDLE_RELEASE_FRAMES"
   uint32_t smaa_frame = 0;
   uint32_t rcas_frame = 0;

   // Latched at present for the frames from the next one on: a frame's prepass, forward and post command lists record in parallel on
   // worker threads between two Presents, so only a per frame value is the same on all of them (D-8). One atomic, read together, aligned
   // to 4 bytes because a 3 byte atomic isn't lock free.
   struct alignas(4) FrameLatch
   {
      bool game_taa = false;   // The last finished frame had the game's TAA resolve (its TAA mode)
      bool sr_active = false;  // Super Resolution runs (D-2): in the game's TAA mode only, on its jitter table
      bool t2x_active = false; // SMAA T2x runs (D-3): likewise, not with Super Resolution
   };
   static_assert(std::atomic<FrameLatch>::is_always_lock_free);
   std::atomic<FrameLatch> frame_latch = FrameLatch{};

   // SMAA T2x's two linear frames (guarded by "smaa_mutex"), and the frame it last resolved (once a frame)
   SMAAT2xFrames t2x_frames;
   std::atomic<uint32_t> t2x_resolved_frame = 0;
   // The frames the game's TAA resolve (its TAA mode) and its FXAA last drew
   std::atomic<uint32_t> game_taa_frame = UINT32_MAX;
   std::atomic<uint32_t> fxaa_frame = UINT32_MAX;
   // The frame whose resolve was drawn with "DSR Resolve Bypass PS" (see "DrawTAAResolve"), and T2x's phase from the jitter it measured
   // (-1: none, that frame is 1x). One atomic: read together.
   struct ResolveBypass
   {
      uint32_t frame = UINT32_MAX;
      int t2x_phase = -1;
   };
   static_assert(std::atomic<ResolveBypass>::is_always_lock_free);
   std::atomic<ResolveBypass> resolve_bypass = ResolveBypass{};

   // The scene (D-8), captured at its draws on any deferred context and kept across frames (the textures persist); read by the post
   // start and the tonemap
   std::shared_mutex scene_mutex;
   com_ptr<ID3D11Resource> scene_depth;               // The scene DSV's R24G8 texture (the resolve's t2)
   com_ptr<ID3D11ShaderResourceView> scene_depth_srv; // R24_UNORM_X8: SMAA predication and the motion vector fill
   com_ptr<ID3D11Resource> scene_color;               // The forward pass' RTV0 (R11G11B10)
   com_ptr<ID3D11Resource> object_motion_vectors;     // The object motion vector draws' RTV0 (R16G16_FLOAT)
   com_ptr<ID3D11ShaderResourceView> object_motion_vectors_srv;
   // The Bink pass' target: the textured UI draw that reads it is the movie, kept by "Hide Gameplay UI"
   com_ptr<ID3D11Resource> video_target;
   // The frame of the last post start
   uint32_t post_start_frame = 0;
   // The fill's output (Luma_DSR_MotionVectorFill.hlsl), and whether it ran this frame (reset at the post start)
   TextureViews motion_vectors;
   bool motion_vectors_filled = false;

   // The upscalers' inputs, guarded by "scene_mutex": the fill's R32F device depth
   TextureViews device_depth;
   // FSR's 1x1 exposure, the tonemap's multiplier ("WriteSRExposure"), and the frame whose tonemap wrote it
   TextureViews sr_exposure;
   uint32_t sr_exposure_frame = UINT32_MAX;
   // The camera FSR needs, measured at the resolve from its $Globals (see "DrawTAAResolve"), guarded by "scene_mutex": the last valid
   // one (the measured 43 degrees, near 0.05, far 3100 until the first)
   struct SRCamera
   {
      float vertical_fov = 0.7504916f; // Radians
      float near_plane = 0.05f;
      float far_plane = 3100.f;
   };
   SRCamera sr_camera;
#if DEVELOPMENT
   // The jitter the last two presents wrote into the table, the last first (pixels, +y down; NaN for the vanilla table), for
   // "jitter_latency". Guarded by "scene_mutex".
   std::array<std::array<float, 2>, 2> written_jitters = {};
#endif
   // The byte size of the resolve's $Globals, learned at its draws (bound at offset 0): "OnMapBufferRegion" keeps a CPU copy of every
   // constant buffer of that size, as the game takes them from a pool
   std::atomic<uint32_t> resolve_globals_size = 0;
   // FSR's and Luma TAA's masks (see "particle_pixel_shaders"), guarded by "scene_mutex": what the particle draws wrote (x reactivity,
   // y transparency & composition, max blended), created and cleared by the fill, which turns it into the upscaler's two R8 masks;
   // and whether this frame's fill wrote those
   TextureViews draws_mask;
   TextureViews reactive_mask;
   TextureViews transparency_mask;
   bool masks_filled = false;
   // XeGTAO (see "RunXeGTAO"), guarded by "scene_mutex". The game's SSAO inputs are captured at its dispatches: the linearize's depth and
   // cb0, and the AO pass' cb0, each copied on the GPU at the dispatch that owns it. Each run consumes the two "captured" flags on the
   // game's deferred context, as AO-PLUMB-3's reset at present doesn't fit a chain recorded off the immediate one. The scratch has the AO
   // texture's size. "gtao_frame" is the frame of the last linearize capture, for "IDLE_RELEASE_FRAMES".
   struct GTAOState
   {
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11Buffer> linearize_cb;
      com_ptr<ID3D11Buffer> ssao_cb;
      bool linearize_captured = false;
      bool ssao_captured = false;
      struct Scratch
      {
         com_ptr<ID3D11UnorderedAccessView> depth_mip_uavs[5]; // R32F view space depth pyramid (XE_GTAO_DEPTH_MIP_LEVELS)
         com_ptr<ID3D11ShaderResourceView> depth_mips_srv;
         com_ptr<ID3D11UnorderedAccessView> working_uavs[2]; // R8G8_UNORM AO + edges ping-pong
         com_ptr<ID3D11ShaderResourceView> working_srvs[2];
         uint2 size = {};
      } scratch;
#if DEVELOPMENT
      // The final upsample's u0 (the game's AO texture) of the last run, the last denoiser's target: the MCP's "gtao.output"
      com_ptr<ID3D11UnorderedAccessView> output_uav;
#endif
   } gtao;
   uint32_t gtao_frame = 0;

   // SMAA ran on this frame's tonemap: FXAA becomes a copy
   std::atomic<bool> scene_antialiased = false;

   // The frame whose resolve split its command list for the upscaler: SMAA and RCAS stand aside
   std::atomic<uint32_t> sr_split_frame = UINT32_MAX;
   // Presents without SR and T2x, see "INPUTS_RELEASE_PRESENTS"
   uint32_t inactive_presents = 0;
   // The particles' pixel shaders with the mask output, by "MotionVectorPatch::ReactiveMode" and hash (null: unpatchable), patched on
   // first use by any recording thread
   std::shared_mutex reactive_shaders_mutex;
   std::unordered_map<uint32_t, com_ptr<ID3D11PixelShader>> reactive_pixel_shaders[size_t(MotionVectorPatch::ReactiveMode::ADDITIVE_ONE) + 1];

   // The upscaler runs on the immediate context, the scene records on deferred ones: the post list is split at the TAA resolve and the
   // first part runs right before the upscaler, when the game executes the rest (Persona 5 Strikers' split, see
   // "OnExecuteSecondaryCommandList")
   struct SRSplit
   {
      com_ptr<ID3D11CommandList> partial;
      com_ptr<ID3D11CommandList> remainder; // Held so its address (the pending split's key) can't be reused
      com_ptr<ID3D11Texture2D> scene_color; // The resolve's t0, the jittered scene
      com_ptr<ID3D11Texture2D> output;      // "sr_output": the resolve's bypass reads it
      bool output_recreated = false;
      com_ptr<ID3D11Texture2D> motion_vectors;
      com_ptr<ID3D11Texture2D> device_depth;
      com_ptr<ID3D11Texture2D> exposure;      // FSR's, null without the last frame's
      com_ptr<ID3D11Texture2D> reactive_mask; // Null when the fill wrote no masks
      com_ptr<ID3D11Texture2D> transparency_mask;
      std::array<float, 2> jitter = {}; // Measured (pixels, +y down)
      SRCamera camera;
   };
   std::shared_mutex split_mutex;
   uint64_t split_context = 0;                              // The context split last, until the game finishes its command list
   SRSplit split;                                           // The last split, likewise
   std::unordered_map<uint64_t, SRSplit> pending_splits;    // By the game's command list (the remainder), until executed
   std::vector<com_ptr<ID3D11Buffer>> no_overwrite_buffers; // Dynamic buffers the game appends to ("D3D11_MAP_WRITE_NO_OVERWRITE")
   // The upscaler's output (R11G11B10, the scene's format and size). We keep our own because Core resets its "sr_output_color" at
   // present, while this frame's post lists may still record.
   TextureViews sr_output;

   // On XeGTAO's last try: the game's SSAO chain is skipped while true
   std::atomic<bool> gtao_succeeded = false;

#if DEVELOPMENT
   // Per frame counts for the MCP, recorded on deferred contexts; the last complete frame's in "last_frame_*"
   std::atomic<uint32_t> smaa_runs = 0;
   std::atomic<uint32_t> smaa_predicated_runs = 0;
   std::atomic<uint32_t> mv_fills = 0;
   // The presents between the table write and the frame that used it: 1 or 2, 0 for neither (or no measurement)
   std::atomic<uint32_t> jitter_latency = 0;
   std::atomic<uint32_t> t2x_resolves = 0; // With a history
   std::atomic<uint32_t> sr_cuts = 0;
   std::atomic<uint32_t> sr_draws = 0;
   std::atomic<uint32_t> reactive_draws = 0;
   std::atomic<uint32_t> hidden_ui_draws = 0;
   std::atomic<uint32_t> ssao_chain_runs = 0; // The game's SSAO linearize dispatches (it's on)
   std::atomic<uint32_t> gtao_runs = 0;
   uint32_t last_frame_ssao_chain_runs = 0;
   uint32_t last_frame_gtao_runs = 0;
   uint32_t last_frame_reactive_draws = 0;
   uint32_t last_frame_hidden_ui_draws = 0;
   uint32_t last_frame_game_taa = 0; // 1: the game's TAA mode
   uint32_t last_frame_sr_cuts = 0;
   uint32_t last_frame_sr_draws = 0;
   uint32_t last_frame_t2x_resolves = 0;
   uint32_t last_frame_smaa_runs = 0;
   uint32_t last_frame_smaa_predicated_runs = 0;
   uint32_t last_frame_mv_fills = 0;
   uint32_t last_frame_jitter_latency = 0;
#endif

   // With "scene_mutex" held
   void ReleaseReactiveMasks()
   {
      draws_mask = {};
      reactive_mask = {};
      transparency_mask = {};
      masks_filled = false;
   }

   // With "scene_mutex" held
   void ReleaseSRInputs()
   {
      ReleaseReactiveMasks();
      device_depth = {};
      sr_exposure = {};
      sr_exposure_frame = UINT32_MAX;
   }
};

static DarkSoulsRemasteredGameDeviceData& GetGameDeviceData(DeviceData& device_data)
{
   return *static_cast<DarkSoulsRemasteredGameDeviceData*>(device_data.game);
}

// QLOC D3D11 x64 port. HDR: the five tonemap variants (Fil_HDR_*) and the present are replaced.
class DarkSoulsRemastered final : public Game
{
   // SMAA on the tonemap's output (gamma 2.2, before the UI, so the UI is never antialiased), with Mirror's Edge's chain: snapshot ->
   // predication CS -> "DrawSMAA" -> optional RCAS, the last pass writing the tonemap's target. SMAA T2x instead draws SMAA into the
   // linear frame of the frame index' parity, then resolves it with the previous one into that target, or into RCAS' input with RCAS.
   // Without "smaa", RCAS alone goes from a snapshot of "rtv" (the tonemap's target or FXAA's canvas) back into it (RCAS-4). "t2x_phase"
   // is T2x's phase of this frame's jitter, -1 for 1x. Returns true if SMAA ran. Nothing is drawn unless the target is a single texture
   // at the output resolution, as SMAA's metrics are the swapchain's.
   static bool RunPostTonemapAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, ID3D11RenderTargetView* rtv, bool smaa, int t2x_phase)
   {
      auto& gd = GetGameDeviceData(device_data);
      com_ptr<ID3D11Resource> target;
      rtv->GetResource(&target);
      uint4 target_size = {};
      DXGI_FORMAT target_format = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(target.get(), target_size, target_format);
      const uint2 size = {target_size.x, target_size.y};
      const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
      if (size != output_size || size.x == 0 || size.y == 0 || target_size.z != 1 || target_size.w != 1 || target_format == DXGI_FORMAT_UNKNOWN)
         return false;

      // DrawSMAA looks its passes up with ".at()": a shader reload must not release them mid-chain (Sunset Overdrive)
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      // All or nothing: skip SMAA this frame while any pass is missing (async load, live reload)
      if (smaa && !HasSMAAShaders(device_data))
         return false;

      const std::unique_lock lock_smaa(gd.smaa_mutex);
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      gd.smaa_frame = frame_index;

      // The views read and write the canvas as the game's target view does (its resource may be typeless)
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      rtv->GetDesc(&rtv_desc);

      // Predication from the R24 scene depth (jittered with T2x, like the color), which maps 1:1 only at the same size. Plain ULTRA
      // when any input is missing (never scale 2.0 with a null texture)
      auto* const predication_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("DSR SMAA Predication CS"));
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11ShaderResourceView> motion_vectors_srv;
      {
         const std::shared_lock lock_scene(gd.scene_mutex);
         if (smaa && g_smaa_predication && predication_cs)
         {
            depth_srv = gd.scene_depth_srv;
         }
         // T2x needs this frame's motion vectors
         if (gd.motion_vectors_filled)
         {
            motion_vectors_srv = gd.motion_vectors.srv;
         }
      }
      if (depth_srv && GetViewTextureSize(depth_srv.get()) != size)
      {
         depth_srv = nullptr;
      }
      if (depth_srv && !EnsureTextureViews(native_device, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.smaa_predication))
      {
         depth_srv = nullptr;
      }

      bool sharpen = g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data);
      if (!smaa && !sharpen)
         return false;
      // SMAA's output is RCAS' input; alone, RCAS reads the snapshot
      if (sharpen && smaa)
      {
         gd.rcas_frame = frame_index;
         sharpen = EnsureTextureViews(native_device, size, rtv_desc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd.smaa_output);
      }

      // The snapshot in the target's format (CopyResource requires identical ones, and it may be typeless: not "EnsureTextureViews")
      uint4 input_size = {};
      DXGI_FORMAT input_format = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(gd.smaa_input_texture.get(), input_size, input_format);
      if (input_size != target_size || input_format != target_format)
      {
         gd.smaa_input_srv.reset();
         gd.smaa_input_texture.reset();
         const CD3D11_TEXTURE2D_DESC input_desc(target_format, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE);
         if (SUCCEEDED(native_device->CreateTexture2D(&input_desc, nullptr, &gd.smaa_input_texture)))
         {
            const CD3D11_SHADER_RESOURCE_VIEW_DESC input_srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, rtv_desc.Format);
            native_device->CreateShaderResourceView(gd.smaa_input_texture.get(), &input_srv_desc, &gd.smaa_input_srv);
         }
      }
      if (!gd.smaa_input_srv)
         return false;
      native_device_context->CopyResource(gd.smaa_input_texture.get(), target.get());
      if (!smaa)
      {
         DrawRCAS(native_device_context, device_data, gd.smaa_input_srv.get(), rtv, g_rcas_sharpness);
         return false;
      }

      // SMAA T2x, once per frame, with its motion vectors at the target's size. Without them this frame is 1x. The phase comes from the
      // jitter the resolve measured (see "DrawTAAResolve").
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("DSR SMAA T2x Blending Weight Calculation PS"));
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("DSR SMAA T2x Neighborhood Blending PS"));
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("DSR SMAA T2x Resolve PS"));
      bool t2x = t2x_phase >= 0 && motion_vectors_srv && GetViewTextureSize(motion_vectors_srv.get()) == size && gd.t2x_resolved_frame != frame_index && copy_vs && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps;
      bool t2x_history = gd.t2x_frames.HasHistory(frame_index);
      if (t2x)
      {
         t2x = gd.t2x_frames.Ensure(native_device, size, &t2x_history);
      }

      if (depth_srv)
      {
         // Unbind the render targets: were the depth still bound as the DSV, D3D11 would silently null its SRV in the predication pass
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         ID3D11UnorderedAccessView* const predication_uav = gd.smaa_predication.uav.get();
         ID3D11ShaderResourceView* const raw_depth_srv = depth_srv.get();
         native_device_context->CSSetUnorderedAccessViews(0, 1, &predication_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &raw_depth_srv);
         native_device_context->CSSetShader(predication_cs, nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         // Unbinding the mask's UAV before DrawSMAA is what makes it readable: an SRV of a resource still bound as a UAV reads as null
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
      }

      // The SMAA shaders read the target size from the Luma settings and, from the Luma data, T2x's subsample indices (the phase's, 0
      // for 1x or an unjittered scene) and the predication scale, in both stages (the resolve too)
      const uint32_t subsample_indices = (t2x ? uint32_t(SMAAT2xFrames::SubsampleIndices(t2x_phase)) : 0);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData, subsample_indices, 0, (depth_srv ? 2.f : 1.f));
      // Rendering into the tonemap's target is safe: SMAA and RCAS sample the snapshot, never the target itself
      ID3D11ShaderResourceView* const predication_srv = (depth_srv ? gd.smaa_predication.srv.get() : nullptr);
      ID3D11RenderTargetView* const smaa_target = (sharpen ? gd.smaa_output.rtv.get() : rtv);
      if (t2x)
      {
         const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = motion_vectors_srv.get()};
         DrawSMAA(native_device, native_device_context, device_data, gd.t2x_frames.rtvs[frame_index & 1].get(), gd.smaa_input_srv.get(), gd.smaa_input_srv.get(), predication_srv, nullptr, &t2x_passes);
         gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, motion_vectors_srv.get(), smaa_target, size, device_data.default_blend_state.get(), t2x_history, frame_index);
         gd.t2x_resolved_frame = frame_index;
#if DEVELOPMENT
         gd.t2x_resolves += (t2x_history ? 1 : 0);
#endif
      }
      else
      {
         DrawSMAA(native_device, native_device_context, device_data, smaa_target, gd.smaa_input_srv.get(), gd.smaa_input_srv.get(), predication_srv);
      }
      if (sharpen)
      {
         DrawRCAS(native_device_context, device_data, gd.smaa_output.srv.get(), rtv, g_rcas_sharpness);
      }

#if DEVELOPMENT
      gd.smaa_runs++;
      gd.smaa_predicated_runs += (depth_srv ? 1 : 0);
      // Calibration aid: SMAA's edges (red = horizontal, green = vertical) or the predication edge-ness (red) replace the frame
      ID3D11ShaderResourceView* const edges_srv = device_data.managed_resources.shader_resource_views["smaa_edge_detection"_h].get();
      ID3D11ShaderResourceView* const debug_srv = (g_smaa_debug_view == 1 ? edges_srv : (g_smaa_debug_view == 2 ? predication_srv : nullptr));
      if (auto* const copy_ps = FindShader(device_data.native_pixel_shaders, "Copy PS"_h); debug_srv && copy_vs && copy_ps)
      {
         DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, copy_ps, debug_srv, rtv, size.x, size.y, false);
      }
#endif
      return true;
   }

   // Scene draws (D-8): depth tested draws on the scene depth, an R24G8 texture at the render (output) resolution: the depth prepass,
   // the forward pass, the object motion vectors. Not the shadow atlas or the smaller passes with their own depth. Captures the
   // scene's depth, color and object motion vectors. True for a scene draw.
   static bool OnSceneDraw(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, uint32_t pixel_shader_hash)
   {
      auto& gd = GetGameDeviceData(device_data);
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(1, &rtv, &dsv);
      if (!dsv)
         return false;
      com_ptr<ID3D11DepthStencilState> depth_stencil_state;
      native_device_context->OMGetDepthStencilState(&depth_stencil_state, nullptr);
      D3D11_DEPTH_STENCIL_DESC depth_stencil_desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
      if (depth_stencil_state)
      {
         depth_stencil_state->GetDesc(&depth_stencil_desc);
      }
      if (!depth_stencil_desc.DepthEnable)
         return false;
      com_ptr<ID3D11Resource> depth;
      dsv->GetResource(&depth);
      // RTV0 is the scene color in the forward pass, the object motion vectors in their draws
      com_ptr<ID3D11Resource> color;
      com_ptr<ID3D11Resource> object_motion_vectors;
      if (rtv)
      {
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
         rtv->GetDesc(&rtv_desc);
         if (rtv_desc.Format == DXGI_FORMAT_R11G11B10_FLOAT)
         {
            rtv->GetResource(&color);
         }
         else if (rtv_desc.Format == DXGI_FORMAT_R16G16_FLOAT && object_motion_vector_pixel_shaders.contains(pixel_shader_hash))
         {
            rtv->GetResource(&object_motion_vectors);
         }
      }

      bool known_depth = false;
      {
         const std::shared_lock lock(gd.scene_mutex);
         known_depth = depth == gd.scene_depth;
         if (known_depth && (!color || color == gd.scene_color) && (!object_motion_vectors || object_motion_vectors == gd.object_motion_vectors))
            return true;
      }
      if (!known_depth)
      {
         D3D11_TEXTURE2D_DESC depth_desc = {};
         if (com_ptr<ID3D11Texture2D> depth_texture; SUCCEEDED(depth->QueryInterface(&depth_texture)))
         {
            depth_texture->GetDesc(&depth_desc);
         }
         if (depth_desc.Format != DXGI_FORMAT_R24G8_TYPELESS || depth_desc.SampleDesc.Count != 1 || depth_desc.Width != UINT(device_data.output_resolution.x) || depth_desc.Height != UINT(device_data.output_resolution.y))
            return false;
      }

      const std::unique_lock lock(gd.scene_mutex);
      if (depth != gd.scene_depth)
      {
         gd.scene_depth = depth;
         gd.scene_depth_srv.reset();
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
         native_device->CreateShaderResourceView(depth.get(), &srv_desc, &gd.scene_depth_srv);
      }
      if (color)
      {
         gd.scene_color = color;
      }
      if (object_motion_vectors && object_motion_vectors != gd.object_motion_vectors)
      {
         gd.object_motion_vectors = object_motion_vectors;
         gd.object_motion_vectors_srv.reset();
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R16G16_FLOAT);
         native_device->CreateShaderResourceView(object_motion_vectors.get(), &srv_desc, &gd.object_motion_vectors_srv);
      }
      return true;
   }

   // FSR and Luma TAA read the masks while the upscaler runs (DLSS and XeSS ignore them, DLSS-Best-Practices TRN-2)
   static bool IsReactiveMaskUsed(DeviceData& device_data)
   {
      return g_sr_reactive_enable && GetGameDeviceData(device_data).frame_latch.load().sr_active && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
   }

   // The game's pixel shader with Core's mask output for "mode", patched from Core's bytecode copy on first use (null if it can't be)
   static ID3D11PixelShader* GetReactivePixelShader(ID3D11Device* native_device, DeviceData& device_data, uint32_t hash, reshade::api::pipeline pipeline, MotionVectorPatch::ReactiveMode mode)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto& shaders = gd.reactive_pixel_shaders[size_t(mode)];
      {
         const std::shared_lock lock(gd.reactive_shaders_mutex);
         if (const auto it = shaders.find(hash); it != shaders.end())
            return it->second.get();
      }
      std::vector<uint8_t> patched;
      std::string error = "no bytecode";
      {
         const std::shared_lock lock(s_mutex_generic);
         if (const auto it = device_data.pipeline_cache_by_pipeline_handle.find(pipeline.handle); it != device_data.pipeline_cache_by_pipeline_handle.end() && it->second->subobjects_cache)
         {
            const auto* desc = static_cast<const reshade::api::shader_desc*>(it->second->subobjects_cache[0].data);
            patched = MotionVectorPatch::PatchPixelShaderReactive(static_cast<const uint8_t*>(desc->code), desc->code_size, REACTIVE_LAYOUT, REACTIVE_SLOT, mode, &error);
         }
      }
      com_ptr<ID3D11PixelShader> shader;
      if (!patched.empty())
      {
         if (const HRESULT hr = native_device->CreatePixelShader(patched.data(), patched.size(), nullptr, &shader); FAILED(hr))
         {
            error = std::format("create 0x{:08X}", uint32_t(hr));
         }
      }
#if DEVELOPMENT
      if (!shader)
      {
         reshade::log::message(reshade::log::level::warning, std::format("[DSR Reactive] PS 0x{:08X} mode {} unpatched: {}", hash, int(mode), error).c_str());
      }
#endif
      // Two threads may patch the same shader: the first one stays
      const std::unique_lock lock(gd.reactive_shaders_mutex);
      return shaders.try_emplace(hash, shader).first->second.get();
   }

   // A particle draw (see "particle_pixel_shaders") onto the scene color, with its mask: the pixel shader's patched version and the
   // fill's mask target at "REACTIVE_SLOT", put back after the draw. The game jitters the draw, so the mask is jittered like the color
   // (FMSK-3). False (the game's draw goes on as is) for any other draw: not blended, other targets bound, no mask target.
   static bool DrawWithReactiveMask(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t pixel_shader_hash, const std::function<void()>& draw)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (cmd_list_data.pipeline_state_original_pixel_shader.handle == 0)
         return false;
      // ALPHA (SRC_ALPHA / INV_SRC_ALPHA: reactivity and transparency & composition), ADDITIVE (SRC_ALPHA / ONE) and ADDITIVE_ONE (ONE /
      // ONE: reactivity from the color), PREMULTIPLIED (ONE / INV_SRC_ALPHA: both, reactivity from the color too). Anything else gets
      // no mask.
      com_ptr<ID3D11BlendState> blend_state;
      native_device_context->OMGetBlendState(&blend_state, nullptr, nullptr);
      if (!blend_state)
         return false;
      D3D11_BLEND_DESC blend_desc;
      blend_state->GetDesc(&blend_desc);
      const D3D11_RENDER_TARGET_BLEND_DESC& rt0_blend = blend_desc.RenderTarget[0];
      if (rt0_blend.RenderTargetWriteMask == 0 || !rt0_blend.BlendEnable || rt0_blend.BlendOp != D3D11_BLEND_OP_ADD)
         return false;
      MotionVectorPatch::ReactiveMode mode = MotionVectorPatch::ReactiveMode::ALPHA;
      if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
      {
         // No-op: the alpha blend, "mode" as initialized
      }
      else if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_ONE)
      {
         mode = MotionVectorPatch::ReactiveMode::ADDITIVE;
      }
      else if (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_ONE)
      {
         mode = MotionVectorPatch::ReactiveMode::ADDITIVE_ONE;
      }
      else if (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
      {
         mode = MotionVectorPatch::ReactiveMode::PREMULTIPLIED;
      }
      else
      {
         return false;
      }
      // The scene color alone
      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
      if (!rtvs[0] || std::any_of(std::begin(rtvs) + 1, std::end(rtvs), [](const auto& rtv)
                         { return rtv != nullptr; }))
         return false;
      com_ptr<ID3D11Resource> color;
      rtvs[0]->GetResource(&color);
      com_ptr<ID3D11RenderTargetView> mask_rtv;
      {
         const std::shared_lock lock_scene(gd.scene_mutex);
         if (color != gd.scene_color)
            return false;
         mask_rtv = gd.draws_mask.rtv;
      }
      if (!mask_rtv || GetViewTextureSize(rtvs[0].get()) != GetViewTextureSize(mask_rtv.get()))
         return false;
      ID3D11PixelShader* const pixel_shader = GetReactivePixelShader(native_device, device_data, pixel_shader_hash, cmd_list_data.pipeline_state_original_pixel_shader, mode);
      if (!pixel_shader)
         return false;

      com_ptr<ID3D11PixelShader> game_pixel_shader;
      native_device_context->PSGetShader(&game_pixel_shader, nullptr, nullptr);
      ID3D11RenderTargetView* targets[REACTIVE_SLOT + 1] = {rtvs[0].get()};
      targets[REACTIVE_SLOT] = mask_rtv.get();
      native_device_context->PSSetShader(pixel_shader, nullptr, 0);
      native_device_context->OMSetRenderTargets(REACTIVE_SLOT + 1, targets, dsv.get());
      draw();
      native_device_context->OMSetRenderTargets(1, targets, dsv.get());
      native_device_context->PSSetShader(game_pixel_shader.get(), nullptr, 0);
#if DEVELOPMENT
      gd.reactive_draws++;
#endif
      return true;
   }

   // The game's $Globals (the bound PS cb0) to CS b0, with its window where the game binds it at an offset into a larger buffer. False
   // if none is bound.
   static bool BindPixelGlobalsToCompute(ID3D11DeviceContext* native_device_context)
   {
      com_ptr<ID3D11DeviceContext1> native_device_context_1;
      native_device_context->QueryInterface(&native_device_context_1);
      com_ptr<ID3D11Buffer> globals;
      UINT first_constant = 0;
      UINT num_constants = 0;
      if (native_device_context_1)
      {
         native_device_context_1->PSGetConstantBuffers1(0, 1, &globals, &first_constant, &num_constants);
      }
      else
      {
         native_device_context->PSGetConstantBuffers(0, 1, &globals);
      }
      if (!globals)
         return false;
      ID3D11Buffer* const globals_buffer = globals.get();
      if (native_device_context_1)
      {
         native_device_context_1->CSSetConstantBuffers1(0, 1, &globals_buffer, &first_constant, &num_constants);
      }
      else
      {
         native_device_context->CSSetConstantBuffers(0, 1, &globals_buffer);
      }
      return true;
   }

   // The motion vectors for SMAA T2x and the upscalers at the TAA resolve, on its deferred context, from the game's $Globals (PS cb0)
   // bound there with this frame's reprojection rows (Luma_DSR_MotionVectorFill.hlsl), "jitter_ndc" taken out of the depth's position;
   // with "sr_inputs" also the upscalers' device depth, with "masks" FSR's and Luma TAA's masks from what the particles wrote. Before
   // the pass draws; its state comes back as it was. False, with nothing recorded, if any output is missing (only the masks are
   // optional). The caller holds "s_mutex_shader_objects".
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, bool sr_inputs, bool masks, const std::array<float, 2>& jitter_ndc)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("DSR Motion Vector Fill CS"));
      if (!fill_cs)
         return false;
      const std::unique_lock lock(gd.scene_mutex);
      if (!gd.scene_depth_srv || !gd.object_motion_vectors_srv)
         return false;
      const uint2 size = GetViewTextureSize(gd.scene_depth_srv.get());
      if (GetViewTextureSize(gd.object_motion_vectors_srv.get()) != size)
         return false;
      if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.motion_vectors))
         return false;
      if (sr_inputs && !EnsureTextureViews(native_device, size, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.device_depth))
         return false;
      // The particles' target, cleared on creation and after each fill, so in GPU order before the next frame's particles: every command
      // list of a frame executes before its Present, and the particles record before the post start
      if (masks && GetViewTextureSize(gd.draws_mask.srv.get()) != size)
      {
         const bool created = EnsureTextureViews(native_device, size, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd.draws_mask) &&
                              EnsureTextureViews(native_device, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.reactive_mask) &&
                              EnsureTextureViews(native_device, size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.transparency_mask);
         if (created)
         {
            constexpr float zero[4] = {};
            native_device_context->ClearRenderTargetView(gd.draws_mask.rtv.get(), zero);
         }
         else
         {
            gd.ReleaseReactiveMasks();
         }
      }
      masks = masks && gd.draws_mask.srv != nullptr;

      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // Were the scene depth still bound as the depth target, D3D11 would silently null its view
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      if (!BindPixelGlobalsToCompute(native_device_context))
      {
         compute_state.Restore(native_device_context);
         graphics_state.Restore(native_device_context);
         return false;
      }
      // The masks' scale and threshold as two halves
      const uint32_t reactive_params = uint32_t(ConvertFloatToHalf(g_sr_reactive_scale)) | (uint32_t(ConvertFloatToHalf(g_sr_reactive_threshold)) << 16);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, uint32_t(g_mv_source), reactive_params, jitter_ndc[0], jitter_ndc[1]);
      ID3D11ShaderResourceView* const srvs[3] = {gd.scene_depth_srv.get(), gd.object_motion_vectors_srv.get(), (masks ? gd.draws_mask.srv.get() : nullptr)};
      ID3D11UnorderedAccessView* const uavs[4] = {gd.motion_vectors.uav.get(), (sr_inputs ? gd.device_depth.uav.get() : nullptr), (masks ? gd.reactive_mask.uav.get() : nullptr),
         (masks ? gd.transparency_mask.uav.get() : nullptr)};
      native_device_context->CSSetShaderResources(0, 3, srvs);
      native_device_context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
      native_device_context->CSSetShader(fill_cs, nullptr, 0);
      native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
      // The restore rebinds the game's views over ours (the UAV is free for the tonemap's SRV)
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
      if (masks)
      {
         // Empty for the next frame's particles
         constexpr float zero[4] = {};
         native_device_context->ClearRenderTargetView(gd.draws_mask.rtv.get(), zero);
      }
      gd.masks_filled = masks;
      gd.motion_vectors_filled = true;
#if DEVELOPMENT
      gd.mv_fills++;
#endif
      return true;
   }

   // FSR's exposure for the next frame (Luma_DSR_SRExposure.hlsl), at the tonemap on its deferred context: the multiplier that tonemap
   // variant applies, from its $Globals (PS cb0) and its 1x1 adapted luminance (t5)
   static void WriteSRExposure(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t pixel_shader_hash)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const exposure_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("DSR SR Exposure CS"));
      if (!exposure_cs)
         return;
      // 0 the adapted luminance, 1 the fixed one, 2 the scene scale (the variants without a curve), 3 none (the menu's)
      uint32_t mode = 3;
      com_ptr<ID3D11ShaderResourceView> adapted_luminance_srv;
      switch (pixel_shader_hash)
      {
      case TONEMAP_PBL_COLADJ_HASH:
         native_device_context->PSGetShaderResources(5, 1, &adapted_luminance_srv);
         mode = (adapted_luminance_srv ? 0 : 3);
         break;
      case TONEMAP_PBL_HASH:
         mode = 1;
         break;
      case TONEMAP_COLADJ_HASH:
      case TONEMAP_PLAIN_HASH:
         mode = 2;
         break;
      default:
         break;
      }

      const std::unique_lock lock_scene(gd.scene_mutex);
      if (!EnsureTextureViews(native_device, uint2{1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.sr_exposure))
         return;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      if (!BindPixelGlobalsToCompute(native_device_context))
      {
         compute_state.Restore(native_device_context);
         return;
      }
      ID3D11ShaderResourceView* const srv = adapted_luminance_srv.get();
      ID3D11UnorderedAccessView* const uav = gd.sr_exposure.uav.get();
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, mode);
      native_device_context->CSSetShaderResources(0, 1, &srv);
      native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
      native_device_context->CSSetShader(exposure_cs, nullptr, 0);
      native_device_context->Dispatch(1, 1, 1);
      compute_state.Restore(native_device_context);
      gd.sr_exposure_frame = cb_luma_global_settings.FrameIndex;
   }

   // XeGTAO's four passes are compiled. The caller holds "s_mutex_shader_objects".
   static bool HasXeGTAOShaders(const DeviceData& device_data)
   {
      return HasShaders(device_data.native_compute_shaders, GTAO_PREFILTER_SHADER_HASH, GTAO_MAIN_SHADER_HASH, GTAO_DENOISE_1_SHADER_HASH, GTAO_DENOISE_2_SHADER_HASH);
   }

   // XeGTAO at the game's SSAO final upsample, on its deferred context, from the inputs its chain's dispatches captured (see
   // "SSAO_LINEARIZE_HASH"): prefilter, main pass (XeGTAO or GT-VBAO) and two denoisers, the last one writing the final upsample's u0 (the
   // game's AO texture). The compute state comes back as it was. False, with nothing dispatched, when an input, a shader or the scratch is
   // missing.
   static bool RunXeGTAO(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      // Held through the dispatches so a shader reload cannot release them mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const auto& shaders = device_data.native_compute_shaders;
      if (!HasXeGTAOShaders(device_data))
         return false;
      // GT-VBAO falls back to XeGTAO's main pass when its shader is missing
      const bool gtvbao = g_gtvbao_enable && HasShaders(shaders, GTVBAO_MAIN_SHADER_HASH);
      // The game's own view of its AO texture: the denoiser writes unorm float4
      com_ptr<ID3D11UnorderedAccessView> output_uav;
      native_device_context->CSGetUnorderedAccessViews(0, 1, &output_uav);
      if (!output_uav)
         return false;
      D3D11_UNORDERED_ACCESS_VIEW_DESC output_desc;
      output_uav->GetDesc(&output_desc);
      if (output_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM || output_desc.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D)
         return false;

      const std::unique_lock lock_scene(gd.scene_mutex);
      // This chain's inputs, consumed by this try
      const bool linearize_captured = std::exchange(gd.gtao.linearize_captured, false);
      const bool ssao_captured = std::exchange(gd.gtao.ssao_captured, false);
      if (!linearize_captured || !ssao_captured)
         return false;
      const uint2 size = GetViewTextureSize(output_uav.get());
      if (size.x == 0 || size.y == 0 || GetViewTextureSize(gd.gtao.depth_srv.get()) != size)
         return false;
      auto& scratch = gd.gtao.scratch;
      if (scratch.size != size)
      {
         scratch = {};
         const CD3D11_TEXTURE2D_DESC depth_mips_desc(DXGI_FORMAT_R32_FLOAT, size.x, size.y, 1, UINT(std::size(scratch.depth_mip_uavs)), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         com_ptr<ID3D11Texture2D> depth_mips;
         bool created = SUCCEEDED(native_device->CreateTexture2D(&depth_mips_desc, nullptr, &depth_mips)) && SUCCEEDED(native_device->CreateShaderResourceView(depth_mips.get(), nullptr, &scratch.depth_mips_srv));
         for (UINT mip = 0; created && mip < depth_mips_desc.MipLevels; mip++)
         {
            const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc(D3D11_UAV_DIMENSION_TEXTURE2D, depth_mips_desc.Format, mip);
            created = SUCCEEDED(native_device->CreateUnorderedAccessView(depth_mips.get(), &uav_desc, &scratch.depth_mip_uavs[mip]));
         }
         const CD3D11_TEXTURE2D_DESC working_desc(DXGI_FORMAT_R8G8_UNORM, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         for (size_t i = 0; created && i < std::size(scratch.working_uavs); i++)
         {
            com_ptr<ID3D11Texture2D> working;
            created = SUCCEEDED(native_device->CreateTexture2D(&working_desc, nullptr, &working)) && SUCCEEDED(native_device->CreateUnorderedAccessView(working.get(), nullptr, &scratch.working_uavs[i])) &&
                      SUCCEEDED(native_device->CreateShaderResourceView(working.get(), nullptr, &scratch.working_srvs[i]));
         }
         if (!created)
         {
            scratch = {};
            return false;
         }
         scratch.size = size;
      }
#if DEVELOPMENT
      gd.gtao.output_uav = output_uav;
#endif

      // The noise pattern cycles only while a temporal accumulator averages it: the upscalers and Luma TAA, or the game's TAA (AO-SR-2).
      // Frozen otherwise, also under SMAA T2x, which replaces the game's TAA and whose two frame blend can't average the pattern.
      const DarkSoulsRemasteredGameDeviceData::FrameLatch latch = gd.frame_latch;
      const uint32_t noise_index = ((latch.sr_active || (latch.game_taa && !latch.t2x_active)) ? (cb_luma_global_settings.FrameIndex % 64) : 0);
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // b0 the linearize's cb0 (ZNear, ZFar), b1 the AO pass' (the camera's FOV)
      ID3D11Buffer* const game_cbs[2] = {gd.gtao.linearize_cb.get(), gd.gtao.ssao_cb.get()};
      native_device_context->CSSetConstantBuffers(0, 2, game_cbs);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, noise_index, uint32_t(g_gtao_debug_view), (gtvbao ? g_gtvbao_final_value_power : g_gtao_final_value_power), g_gtao_radius_override);
      ID3D11SamplerState* const point_sampler = device_data.sampler_state_point.get();
      native_device_context->CSSetSamplers(0, 1, &point_sampler);
      // The final upsample's own views go first. Each pass then binds its destination UAVs before its source SRV: D3D11 otherwise nulls an
      // SRV that still aliases the previous pass' bound UAV (AO-PLUMB-1). The depth is no DSV here: the linearize read it in the same state.
      ID3D11ShaderResourceView* const null_srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
      ID3D11UnorderedAccessView* const null_uavs[D3D11_1_UAV_SLOT_COUNT] = {};
      native_device_context->CSSetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, null_srvs);
      native_device_context->CSSetUnorderedAccessViews(0, device_data.uav_max_count, null_uavs, nullptr);
      const auto pass = [&](uint32_t shader_name_hash, UINT uav_count, ID3D11UnorderedAccessView* const* uavs, ID3D11ShaderResourceView* srv, UINT groups_x, UINT groups_y)
      {
         native_device_context->CSSetShaderResources(0, 1, null_srvs);
         native_device_context->CSSetUnorderedAccessViews(0, uav_count, uavs, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &srv);
         native_device_context->CSSetShader(FindShader(shaders, shader_name_hash), nullptr, 0);
         native_device_context->Dispatch(groups_x, groups_y, 1);
         native_device_context->CSSetUnorderedAccessViews(0, uav_count, null_uavs, nullptr);
      };
      ID3D11UnorderedAccessView* const mip_uavs[] = {scratch.depth_mip_uavs[0].get(), scratch.depth_mip_uavs[1].get(), scratch.depth_mip_uavs[2].get(), scratch.depth_mip_uavs[3].get(), scratch.depth_mip_uavs[4].get()};
      ID3D11UnorderedAccessView* const working_uavs[] = {scratch.working_uavs[0].get(), scratch.working_uavs[1].get()};
      ID3D11UnorderedAccessView* const output = output_uav.get();
      pass(GTAO_PREFILTER_SHADER_HASH, UINT(std::size(mip_uavs)), mip_uavs, gd.gtao.depth_srv.get(), (size.x + 15) / 16, (size.y + 15) / 16);
      pass((gtvbao ? GTVBAO_MAIN_SHADER_HASH : GTAO_MAIN_SHADER_HASH), 1, &working_uavs[0], scratch.depth_mips_srv.get(), (size.x + 7) / 8, (size.y + 7) / 8);
      pass(GTAO_DENOISE_1_SHADER_HASH, 1, &working_uavs[1], scratch.working_srvs[0].get(), (size.x + 15) / 16, (size.y + 7) / 8);
      pass(GTAO_DENOISE_2_SHADER_HASH, 1, &output, scratch.working_srvs[1].get(), (size.x + 15) / 16, (size.y + 7) / 8);
#if DEVELOPMENT
      QueueInjectedPassTrace(native_device_context, (gtvbao ? "Luma GT-VBAO" : "Luma XeGTAO"), output);
#endif
      compute_state.Restore(native_device_context);
      return true;
   }

   // The CPU copies of the constant buffers of the resolve's $Globals size ("resolve_globals_size"), per recording thread and buffer: the
   // deferred contexts record in parallel, each on one thread, and the game takes its post $Globals from a pool, another buffer each
   // frame. "complete" once a redirected Map was unmapped with no other Map of the buffer after it on this thread.
   struct GlobalsCopy
   {
      uint64_t buffer = 0;
      std::vector<uint8_t> bytes;
      void* mapped = nullptr; // The game's pointer while a redirected Map is open
      bool complete = false;
   };
   static inline thread_local std::unordered_map<uint64_t, GlobalsCopy> resolve_globals_copies;

   // The upscaler's split (D-2) at the TAA resolve, right after the fill on the same deferred context: everything recorded so far becomes
   // the partial command list, which runs before the upscaler (see "OnExecuteSecondaryCommandList"). "scene_color" is the resolve's t0,
   // "globals" the CPU copy of its $Globals, "jitter" the measured one. Returns the upscaler's output for the resolve's bypass, null if
   // the frame can't split (not deferred, the scene not the motion vectors' shape, no output): it runs without the upscaler.
   static com_ptr<ID3D11ShaderResourceView> SplitForSR(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11Resource* scene_color, const GlobalsCopy& globals, const std::array<float, 2>& jitter)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (native_device_context->GetType() != D3D11_DEVICE_CONTEXT_DEFERRED || !scene_color)
         return nullptr;
      DarkSoulsRemasteredGameDeviceData::SRSplit split = {.jitter = jitter};
      {
         const std::shared_lock lock_scene(gd.scene_mutex);
         split.motion_vectors = gd.motion_vectors.texture;
         split.device_depth = gd.device_depth.texture;
         // Written by the last frame's tonemap, which executed before its present
         if (cb_luma_global_settings.FrameIndex - gd.sr_exposure_frame == 1)
         {
            split.exposure = gd.sr_exposure.texture;
         }
         if (gd.masks_filled)
         {
            split.reactive_mask = gd.reactive_mask.texture;
            split.transparency_mask = gd.transparency_mask.texture;
         }
         split.camera = gd.sr_camera;
      }
      scene_color->QueryInterface(&split.scene_color);
      if (!split.scene_color || !split.motion_vectors || !split.device_depth)
         return nullptr;
      D3D11_TEXTURE2D_DESC scene_desc;
      D3D11_TEXTURE2D_DESC motion_vectors_desc;
      split.scene_color->GetDesc(&scene_desc);
      split.motion_vectors->GetDesc(&motion_vectors_desc);
      if (scene_desc.Width != motion_vectors_desc.Width || scene_desc.Height != motion_vectors_desc.Height || scene_desc.SampleDesc.Count != 1 || scene_desc.Format != DXGI_FORMAT_R11G11B10_FLOAT)
         return nullptr;
      com_ptr<ID3D11ShaderResourceView> output_srv;
      {
         const std::unique_lock lock(gd.split_mutex);
         // Held through the recreation, so a new texture can't take its address
         const com_ptr<ID3D11Texture2D> previous_output = gd.sr_output.texture;
         if (!EnsureTextureViews(native_device, uint2{scene_desc.Width, scene_desc.Height}, scene_desc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.sr_output))
            return nullptr;
         split.output = gd.sr_output.texture;
         split.output_recreated = split.output != previous_output;
         output_srv = gd.sr_output.srv;
      }
      if (FAILED(native_device_context->FinishCommandList(TRUE, &split.partial)))
         return nullptr;
      // The remainder is a new command list, where a dynamic buffer holds what its first discard there wrote: the resolve's $Globals
      // again, from the copy
      auto* const globals_buffer = reinterpret_cast<ID3D11Buffer*>(globals.buffer);
      if (D3D11_MAPPED_SUBRESOURCE mapped; SUCCEEDED(native_device_context->Map(globals_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      {
         std::memcpy(mapped.pData, globals.bytes.data(), globals.bytes.size());
         native_device_context->Unmap(globals_buffer, 0);
      }

      const std::unique_lock lock(gd.split_mutex);
      // The game doesn't know its command list restarted: its next "D3D11_MAP_WRITE_NO_OVERWRITE" map fails without a discard first
      // (P5S lost its UI text). Data appended before the split is lost.
      for (const auto& buffer : gd.no_overwrite_buffers)
      {
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (SUCCEEDED(native_device_context->Map(buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         {
            native_device_context->Unmap(buffer.get(), 0);
         }
      }
      gd.split = std::move(split);
      gd.split_context = reinterpret_cast<uint64_t>(native_device_context);
      gd.sr_split_frame = cb_luma_global_settings.FrameIndex;
#if DEVELOPMENT
      gd.sr_cuts++;
#endif
      return output_srv;
   }

   // While SR or T2x runs (or the MV debug view), a whole rewrite ("D3D11_MAP_WRITE_DISCARD" at 0) of a constant buffer of the resolve's
   // $Globals size goes to this thread's copy of it ("resolve_globals_copies"), then to the game's pointer at its Unmap (Core's
   // "PatchedDraws::ObjectConstants::OnMap" model: a mapped pointer must not be read back). And a deferred context's first map of a dynamic buffer in a command list must discard, so
   // the split discards these (see "no_overwrite_buffers"), collected while the upscaler runs.
   static void OnMapBufferRegion(reshade::api::device* device, reshade::api::resource resource, uint64_t offset, uint64_t size, reshade::api::map_access access, void** data)
   {
      if (access != reshade::api::map_access::write_discard && access != reshade::api::map_access::write_only)
         return;
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& gd = GetGameDeviceData(*device_data);
      const DarkSoulsRemasteredGameDeviceData::FrameLatch latch = gd.frame_latch;
      auto& copies = resolve_globals_copies;
      auto copy = copies.find(resource.handle);
      if (copy != copies.end())
      {
         copy->second.complete = false;
      }
      const uint32_t globals_size = gd.resolve_globals_size;
      if (globals_size != 0 && access == reshade::api::map_access::write_discard && offset == 0 && (latch.sr_active || latch.t2x_active || g_mv_debug_view))
      {
         if (copy == copies.end())
         {
            D3D11_BUFFER_DESC desc;
            reinterpret_cast<ID3D11Buffer*>(resource.handle)->GetDesc(&desc);
            if (desc.ByteWidth == globals_size && (desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0)
            {
               // ponytail: the pool's size bounds this; a released buffer's copy stays until the cap drops the closed ones
               if (copies.size() >= 64)
               {
                  std::erase_if(copies, [](const auto& entry)
                     { return entry.second.mapped == nullptr; });
               }
               // Not cleared at each Map: whatever the game leaves unwritten keeps the last values
               copy = copies.emplace(resource.handle, GlobalsCopy{.buffer = resource.handle, .bytes = std::vector<uint8_t>(desc.ByteWidth)}).first;
            }
         }
         if (copy != copies.end())
         {
            copy->second.mapped = std::exchange(*data, copy->second.bytes.data());
         }
      }
      // "D3D11_MAP_WRITE_NO_OVERWRITE" and "D3D11_MAP_WRITE" (staging, filtered by the usage below) are reported as write only
      if (access != reshade::api::map_access::write_only || !latch.sr_active)
         return;
      auto* const buffer = reinterpret_cast<ID3D11Buffer*>(resource.handle);
      const auto is_known = [&]
      {
         return std::ranges::find(gd.no_overwrite_buffers, buffer, [](const auto& known)
                   { return known.get(); }) != gd.no_overwrite_buffers.end();
      };
      // Every recording thread maps here: a known buffer (the common case) takes only the shared lock
      {
         const std::shared_lock lock(gd.split_mutex);
         if (is_known())
            return;
      }
      D3D11_BUFFER_DESC desc;
      buffer->GetDesc(&desc);
      if (desc.Usage != D3D11_USAGE_DYNAMIC)
         return;
      const std::unique_lock lock(gd.split_mutex);
      if (is_known())
         return;
      // ponytail: cap as P5S; a released buffer stays referenced until the cap clears the list
      if (gd.no_overwrite_buffers.size() >= 16)
      {
         gd.no_overwrite_buffers.clear();
      }
      gd.no_overwrite_buffers.emplace_back(buffer);
   }

   // A redirected Map's write reaches the buffer (see "OnMapBufferRegion"), whatever the latch says now
   static void OnUnmapBufferRegion(reshade::api::device* device, reshade::api::resource resource)
   {
      auto& copies = resolve_globals_copies;
      const auto copy = copies.find(resource.handle);
      if (copy == copies.end() || !copy->second.mapped)
         return;
      std::memcpy(std::exchange(copy->second.mapped, nullptr), copy->second.bytes.data(), copy->second.bytes.size());
      copy->second.complete = true;
   }

   // The game's TAA resolve, once a frame, while SR or T2x writes the game's jitter table (see "OnPresent"): the jitter this frame used
   // and FSR's camera, measured from the CPU copy of its $Globals; the motion vectors; the upscaler's split (D-2); then the resolve drawn
   // with "DSR Resolve Bypass PS" in the game's state, t0 the upscaler's output under SR, the jittered scene under T2x (resolved after
   // the tonemap). A frame without the measurement, the bypass shader, the motion vectors or, under SR, the split keeps the vanilla
   // resolve, without SR and T2x. The MV debug view runs the fill alone.
   static DrawOrDispatchOverrideType DrawTAAResolve(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func)
   {
      auto& gd = GetGameDeviceData(device_data);
      const DarkSoulsRemasteredGameDeviceData::FrameLatch latch = gd.frame_latch;
      if (!latch.sr_active && !latch.t2x_active && !g_mv_debug_view)
         return DrawOrDispatchOverrideType::None;
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;

      // Its $Globals, bound at offset 0 (the copy is of the whole buffer)
      com_ptr<ID3D11Buffer> globals;
      UINT first_constant = 0;
      UINT num_constants = 0;
      if (com_ptr<ID3D11DeviceContext1> native_device_context_1; SUCCEEDED(native_device_context->QueryInterface(&native_device_context_1)))
      {
         native_device_context_1->PSGetConstantBuffers1(0, 1, &globals, &first_constant, &num_constants);
      }
      const GlobalsCopy* copy = nullptr;
      if (globals && first_constant == 0)
      {
         D3D11_BUFFER_DESC desc;
         globals->GetDesc(&desc);
         gd.resolve_globals_size = desc.ByteWidth;
         if (const auto found = resolve_globals_copies.find(reinterpret_cast<uint64_t>(globals.get())); found != resolve_globals_copies.end())
         {
            copy = &found->second;
         }
      }

      // The jitter's NDC translation T is the jittered view-clip (c63, c64, c66 its x, y, w rows) times the inverse unjittered one
      // (c58..c61): its last column, the jitter, is those rows dotted with the inverse's last column
      std::array<float, 2> jitter_ndc = {};
      std::array<float, 2> jitter = {};
      bool measured = false;
      DarkSoulsRemasteredGameDeviceData::SRCamera camera;
      bool camera_valid = false;
      if (copy && copy->complete && copy->bytes.size() >= 76 * sizeof(float4))
      {
         const auto row = [&](size_t index)
         {
            float4 value;
            std::memcpy(&value, copy->bytes.data() + index * sizeof(float4), sizeof(value));
            return value;
         };
         const auto dot = [](const float4& a, const float4& b)
         { return a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w; };
         const float4 inverse_column_3 = {row(58).w, row(59).w, row(60).w, row(61).w};
         const float w = dot(row(66), inverse_column_3);
         jitter_ndc = {dot(row(63), inverse_column_3) / w, dot(row(64), inverse_column_3) / w};
         jitter = {jitter_ndc[0] * device_data.output_resolution.x * 0.5f, jitter_ndc[1] * device_data.output_resolution.y * -0.5f};
         // Finite and within a pixel (the Halton's span is half a pixel each way)
         measured = std::abs(jitter[0]) <= 1.f && std::abs(jitter[1]) <= 1.f;
         // c75, the previous view-clip's y row, is P11 times the (orthonormal) view's up axis: its length is 1 / tan(fov / 2). The forward
         // Z linearization c8 gives near at device depth 0 and far at 1.
         const float4 depth_linearize = row(8);
         const float4 view_clip_y = row(75);
         camera = {
            .vertical_fov = 2.f * std::atan(1.f / std::sqrt(view_clip_y.x * view_clip_y.x + view_clip_y.y * view_clip_y.y + view_clip_y.z * view_clip_y.z)),
            .near_plane = depth_linearize.w / depth_linearize.y,
            .far_plane = depth_linearize.w / (depth_linearize.y + depth_linearize.z),
         };
         // Finite and plausible: an FOV in (0, pi), 0 < near < far
         camera_valid = camera.vertical_fov > 0.f && camera.vertical_fov < 3.14159265f && camera.near_plane > 0.f && camera.far_plane > camera.near_plane && camera.far_plane <= FLT_MAX;
      }
      if (measured)
      {
         const std::unique_lock lock_scene(gd.scene_mutex);
         if (camera_valid)
         {
            gd.sr_camera = camera;
         }
#if DEVELOPMENT
         const auto used = [&](const std::array<float, 2>& written)
         { return std::abs(written[0] - jitter[0]) <= 0.01f && std::abs(written[1] - jitter[1]) <= 0.01f; };
         gd.jitter_latency = (used(gd.written_jitters[0]) ? 1 : (used(gd.written_jitters[1]) ? 2 : 0));
#endif
      }
      else
      {
         jitter_ndc = {};
#if DEVELOPMENT
         gd.jitter_latency = 0;
#endif
      }

      // Held through the fill and the bypass draw so a shader reload cannot release them mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const bool can_redraw = original_draw_dispatch_func && *original_draw_dispatch_func;
      ID3D11PixelShader* const bypass_ps = ((measured && can_redraw) ? FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("DSR Resolve Bypass PS")) : nullptr);
      const bool bypass = (latch.sr_active || latch.t2x_active) && bypass_ps;
      if (!bypass && !g_mv_debug_view)
         return DrawOrDispatchOverrideType::None;
      const bool filled = FillMotionVectors(native_device, native_device_context, cmd_list_data, device_data, latch.sr_active, IsReactiveMaskUsed(device_data), jitter_ndc);
      com_ptr<ID3D11ShaderResourceView> game_scene_srv;
      native_device_context->PSGetShaderResources(0, 1, &game_scene_srv);
      com_ptr<ID3D11ShaderResourceView> sr_output_srv;
      if (bypass && filled && latch.sr_active && game_scene_srv)
      {
         com_ptr<ID3D11Resource> scene_color;
         game_scene_srv->GetResource(&scene_color);
         sr_output_srv = SplitForSR(native_device, native_device_context, device_data, scene_color.get(), *copy, jitter);
      }
      // Without this frame's motion vectors or, under SR, its split: the vanilla resolve, on Luma's jitter
      if (!bypass || !filled || (latch.sr_active && !sr_output_srv))
         return DrawOrDispatchOverrideType::None;

      com_ptr<ID3D11PixelShader> game_pixel_shader;
      native_device_context->PSGetShader(&game_pixel_shader, nullptr, nullptr);
      native_device_context->PSSetShader(bypass_ps, nullptr, 0);
      if (sr_output_srv)
      {
         ID3D11ShaderResourceView* const output_srv = sr_output_srv.get();
         native_device_context->PSSetShaderResources(0, 1, &output_srv);
      }
      // Returning Replaced skips Core's per-pass SetLumaConstantBuffers
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData, 0, 0, jitter_ndc[0], jitter_ndc[1]);
      updated_cbuffers = true;
      (*original_draw_dispatch_func)();
      ID3D11ShaderResourceView* const scene_srv = game_scene_srv.get();
      native_device_context->PSSetShaderResources(0, 1, &scene_srv);
      native_device_context->PSSetShader(game_pixel_shader.get(), nullptr, 0);
      // T2x's phase is the sample offset the jitter matches (see "OnPresent")
      int t2x_phase = -1;
      for (const int phase : {0, 1})
      {
         const float shift = SMAAT2xFrames::JitterShift(phase);
         if (latch.t2x_active && Math::AlmostEqual(jitter[0], shift, 0.02f) && Math::AlmostEqual(jitter[1], shift, 0.02f))
         {
            t2x_phase = phase;
         }
      }
      gd.resolve_bypass = {.frame = frame_index, .t2x_phase = t2x_phase};
      return DrawOrDispatchOverrideType::Replaced;
   }

   // For the game's "FinishCommandList" (command list, then deferred context) and "ExecuteCommandList" (immediate context, then command
   // list, before it runs). A list finished after a split is the post list's remainder: on its execution the split's first part runs,
   // then the upscaler writes the output the resolve's bypass reads, the current scene where it didn't draw.
   static void OnExecuteSecondaryCommandList(reshade::api::command_list* cmd_list, reshade::api::command_list* secondary_cmd_list)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& gd = GetGameDeviceData(*device_data);
      auto* const native = reinterpret_cast<ID3D11DeviceChild*>(cmd_list->get_native());
      if (com_ptr<ID3D11CommandList> finished; SUCCEEDED(native->QueryInterface(&finished)))
      {
         const std::unique_lock lock(gd.split_mutex);
         if (gd.split.partial && secondary_cmd_list->get_native() == gd.split_context)
         {
            // ponytail: cap as P5S, in case the game drops a command list without executing it
            if (gd.pending_splits.size() >= 4)
            {
               gd.pending_splits.clear();
            }
            gd.split.remainder = finished;
            gd.pending_splits[reinterpret_cast<uint64_t>(finished.get())] = std::move(gd.split);
            gd.split = {};
            gd.split_context = 0;
         }
         return;
      }
      com_ptr<ID3D11DeviceContext> native_device_context;
      if (FAILED(native->QueryInterface(&native_device_context)))
         return;
      DarkSoulsRemasteredGameDeviceData::SRSplit split;
      {
         const std::unique_lock lock(gd.split_mutex);
         const auto it = gd.pending_splits.find(secondary_cmd_list->get_native());
         if (it == gd.pending_splits.end())
            return;
         split = std::move(it->second);
         gd.pending_splits.erase(it);
      }
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context.get(), device_data->uav_max_count);
      compute_state.Cache(native_device_context.get(), device_data->uav_max_count);
      // Always, even if the upscaler went away meanwhile: it starts the game's frame
      native_device_context->ExecuteCommandList(split.partial.get(), FALSE);

      // NGX and FSR run on the immediate context only (the game could execute the remainder into another command list)
      bool drawn = false;
      if (native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && gd.frame_latch.load().sr_active)
      {
         D3D11_TEXTURE2D_DESC scene_desc;
         split.scene_color->GetDesc(&scene_desc);
         const SRDrawLock sr = LockSRForDraw(*device_data);
         if (sr.implementation)
         {
            const SR::SettingsData settings_data = {
               .output_width = scene_desc.Width,
               .output_height = scene_desc.Height,
               .render_width = scene_desc.Width,
               .render_height = scene_desc.Height,
               // The linear scene (R11G11B10), before the game's exposure (in the tonemap)
               .hdr = true,
               .inverted_depth = false,
               // The game's object motion vectors carry no jitter (P-3); the fill de-jitters the camera's
               .mvs_jittered = false,
               // The motion vectors are UV deltas, previous minus current
               .mvs_x_scale = float(scene_desc.Width),
               .mvs_y_scale = float(scene_desc.Height),
               .auto_exposure = sr.type != SR::Type::FSR,
               .render_preset = dlss_render_preset,
            };
            sr.implementation->UpdateSettings(sr.instance_data, native_device_context.get(), settings_data);
            const SR::SuperResolutionImpl::DrawData draw_data = {
               .reset = device_data->force_reset_sr || split.output_recreated,
               .output_recreated = split.output_recreated,
               .output_color = split.output.get(),
               .source_color = split.scene_color.get(),
               .motion_vectors = split.motion_vectors.get(),
               .depth_buffer = split.device_depth.get(),
               // The tonemap's multiplier for FSR, whose auto exposure is off (the others have their own)
               .exposure = (sr.type == SR::Type::FSR ? split.exposure.get() : nullptr),
               // Null without the masks; FSR and Luma TAA read them (FMSK-2)
               .bias_mask = split.reactive_mask.get(),
               .transparency_alpha = split.transparency_mask.get(),
               .render_width = scene_desc.Width,
               .render_height = scene_desc.Height,
               // As applied (pixels, +y down)
               .jitter_x = split.jitter[0],
               .jitter_y = split.jitter[1],
               .vert_fov = split.camera.vertical_fov,
               .near_plane = split.camera.near_plane,
               .far_plane = split.camera.far_plane,
            };
            drawn = sr.implementation->Draw(sr.instance_data, native_device_context.get(), draw_data);
            device_data->has_drawn_sr = drawn && sr.implementation->IsReady(sr.instance_data);
         }
#if DEVELOPMENT
         gd.sr_draws += (drawn ? 1 : 0);
#endif
         // Back to SMAA until the upscaler is picked again
         device_data->sr_suppressed = !drawn;
      }
      // The bypass then shows the current frame, never a stale or black output
      if (!drawn)
      {
         native_device_context->CopyResource(split.output.get(), split.scene_color.get());
      }
      compute_state.Restore(native_device_context.get());
      graphics_state.Restore(native_device_context.get());
   }

public:
   // ReShade events of the split, of the resolve's $Globals copy and of FSR's masks (every game blend state max blends "REACTIVE_SLOT",
   // see "DrawWithReactiveMask"), once per dll load (DllMain): "OnInit" can run twice, and a duplicate callback would run twice
   static void SetEvents(bool enable)
   {
      if (enable)
      {
         reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
         reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
         reshade::register_event<reshade::addon_event::execute_secondary_command_list>(OnExecuteSecondaryCommandList);
         reshade::register_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<UNUSED_TARGET_SLOT, REACTIVE_SLOT>);
      }
      else
      {
         reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
         reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
         reshade::unregister_event<reshade::addon_event::execute_secondary_command_list>(OnExecuteSecondaryCommandList);
         reshade::unregister_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<UNUSED_TARGET_SLOT, REACTIVE_SLOT>);
      }
   }

   std::unique_ptr<std::byte[]> PatchShaderBytecodeSync(const std::byte* code, size_t& size, reshade::api::pipeline_subobject_type type, uint64_t shader_hash, const std::byte* shader_object, size_t shader_object_size) override
   {
      if (type != reshade::api::pipeline_subobject_type::pixel_shader)
         return nullptr;
      if (canvas_saturated_pixel_shaders.contains(uint32_t(shader_hash)))
         return DXBC::ClampOutput0(code, &size);
      return nullptr;
   }

   void OnInit(bool async) override
   {
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", '1', true, false, "0 - SDR: Vanilla (clamped reference)\n1 - HDR: extended native tonemap (tangent above Hable's inflection, Reinhard's mid gray) + MacLeod-Boynton hue emulation + C-infinity display map (SDR displays: the vanilla tonemap with a shoulder to 1 from 0.8 in place of its clipping)", 1},
         {"XE_GTAO_QUALITY", '3', true, false, "XeGTAO quality (slice count)\n0 - Low\n1 - Medium\n2 - High\n3 - Very High\n4 - Ultra", 4},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      // Core registers the 6 SMAA passes and RCAS (ENABLE_RCAS). SMAA predication: the R24 scene depth -> R16F plane-deviation edge-ness
      native_shaders_definitions.emplace(CompileTimeStringHash("DSR SMAA Predication CS"),
         ShaderDefinition{.file_name = "Luma_DSR_SMAAPredication", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // SMAA T2x's own passes ("SMAA_T2X" in Luma_SMAA_impl.hlsl; the edge detection and the vertex shaders are 1x's) and its motion
      // vectors
      native_shaders_definitions.emplace(CompileTimeStringHash("DSR SMAA T2x Blending Weight Calculation PS"),
         ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_blending_weight_calculation_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("DSR SMAA T2x Neighborhood Blending PS"),
         ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_neighborhood_blending_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("DSR SMAA T2x Resolve PS"),
         ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_resolve_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("DSR Motion Vector Fill CS"),
         ShaderDefinition{.file_name = "Luma_DSR_MotionVectorFill", .type = reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(CompileTimeStringHash("DSR SR Exposure CS"),
         ShaderDefinition{.file_name = "Luma_DSR_SRExposure", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // The TAA resolve's stand-in under SR and T2x (see "DrawTAAResolve")
      native_shaders_definitions.emplace(CompileTimeStringHash("DSR Resolve Bypass PS"),
         ShaderDefinition{.file_name = "Luma_DSR_ResolveBypass", .type = reshade::api::pipeline_subobject_type::pixel_shader});
      // XeGTAO in place of the game's SSAO (see "RunXeGTAO")
      native_shaders_definitions.emplace(GTAO_PREFILTER_SHADER_HASH, ShaderDefinition{"Luma_DSR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "prefilter_depths16x16_cs"});
      native_shaders_definitions.emplace(GTAO_MAIN_SHADER_HASH, ShaderDefinition{"Luma_DSR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "main_pass_cs"});
      native_shaders_definitions.emplace(GTVBAO_MAIN_SHADER_HASH, ShaderDefinition{"Luma_DSR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "gtvbao_main_pass_cs"});
      native_shaders_definitions.emplace(GTAO_DENOISE_1_SHADER_HASH, ShaderDefinition{"Luma_DSR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "0"}}});
      native_shaders_definitions.emplace(GTAO_DENOISE_2_SHADER_HASH, ShaderDefinition{"Luma_DSR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "1"}}});

#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"smaa_predication", &g_smaa_predication}, {"hide_ui", &g_hide_ui}, {"mv_debug_view", &g_mv_debug_view},
         {"sr_reactive_enable", &g_sr_reactive_enable}, {"gtao_enable", &g_gtao_enable}, {"gtvbao_enable", &g_gtvbao_enable}, { "sr_reactive_debug_view",
            &g_sr_reactive_debug_view }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f},
         {"gtao_final_value_power", &g_gtao_final_value_power, 0.3f, 4.5f}, {"gtvbao_final_value_power", &g_gtvbao_final_value_power, 0.3f, 4.5f}, {"gtao_radius_override", &g_gtao_radius_override, 0.f, 5.f}});
      Mcp::RegisterInts({{"smaa_debug_view", &g_smaa_debug_view, 0, 2}, {"mv_debug", &g_mv_source, 0, 3}, {"gtao_debug_view", &g_gtao_debug_view, 0, 4}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.input", smaa_input_texture), MCP_GAME_TEXTURE("smaa.pred_mask", smaa_predication.texture), MCP_GAME_TEXTURE("smaa.output", smaa_output.texture),
         MCP_GAME_TEXTURE("mv.full", motion_vectors.texture), MCP_GAME_TEXTURE("scene.depth", scene_depth), MCP_GAME_TEXTURE("scene.color", scene_color), MCP_GAME_TEXTURE("mv.device_depth", device_depth.texture), MCP_GAME_TEXTURE("sr.exposure", sr_exposure.texture),
         MCP_GAME_TEXTURE("sr.reactive", reactive_mask.texture), MCP_GAME_TEXTURE("sr.transparency", transparency_mask.texture), MCP_GAME_TEXTURE("sr.draws_mask", draws_mask.texture),
         MCP_GAME_TEXTURE("mv.object", object_motion_vectors), MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames.textures[0]),
         MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames.textures[1]),
         // "gtao.output" is the game's AO texture, which XeGTAO's last denoiser writes
         MCP_GAME_TEXTURE("gtao.depth_mips", gtao.scratch.depth_mips_srv), MCP_GAME_TEXTURE("gtao.working_0", gtao.scratch.working_srvs[0]), MCP_GAME_TEXTURE("gtao.working_1", gtao.scratch.working_srvs[1]),
         MCP_GAME_TEXTURE("gtao.output", gtao.output_uav), MCP_GAME_TEXTURE("sr.output", sr_output.texture)});
#endif
      sr_game_tooltip = "DLAA only (no upscaling). Needs Anti-Aliasing set to TAA in the game's options, which it replaces.\n";

      // The canvas stays in gamma space: the UI blends onto it after the tonemap. The tonemap pre-scales by Game/UI paper white
      // (UI_DRAW_TYPE 2), composition encodes scRGB.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // Scene and UI paper white sliders (the UI one needs UI_DRAW_TYPE >= 1 and no OS reference white)
      use_os_reference_white_level = false;

      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.ColorGradingIntensity = 1.f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      default_luma_global_game_settings.Dithering = 1.f;
      // Bink bypasses the scene passes: without AutoHDR the movies sit flat at paper white. BL2's calibrated pair.
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new DarkSoulsRemasteredGameDeviceData;
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      auto& gd = GetGameDeviceData(device_data);
      Mcp::RegisterCounters({{"smaa", &gd.last_frame_smaa_runs}, {"smaa_predicated", &gd.last_frame_smaa_predicated_runs}, {"jitter_latency", &gd.last_frame_jitter_latency}, {"mv_fills", &gd.last_frame_mv_fills},
                               {"t2x_resolves", &gd.last_frame_t2x_resolves}, {"sr_cuts", &gd.last_frame_sr_cuts}, {"sr_draws", &gd.last_frame_sr_draws},
                               {"reactive_draws", &gd.last_frame_reactive_draws}, {"hidden_ui_draws", &gd.last_frame_hidden_ui_draws}, {"ssao.chain_ran", &gd.last_frame_ssao_chain_runs}, {"gtao.ran", &gd.last_frame_gtao_runs}, { "game_taa",
                                  &gd.last_frame_game_taa }},
         &device_data);
#endif
   }

   void OnDestroyDeviceData(DeviceData& device_data) override
   {
#if DEVELOPMENT
      Mcp::Unregister(&device_data);
#endif
      Game::OnDestroyDeviceData(device_data);
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& gd = GetGameDeviceData(device_data);
      // The upscaler and T2x for the frames from the next one on, in the game's TAA mode only, on its jitter table. The upscaler
      // replaces T2x.
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      const bool game_taa = gd.game_taa_frame == frame_index;
      const bool sr_selected = LatchSRFrame(device_data);
      const bool t2x_selected = g_smaa_enable && g_smaa_t2x;
      const bool table_found = game_taa && (sr_selected || t2x_selected) && g_jitter_table.Find();
      const bool sr_active = sr_selected && table_found;
      const bool t2x_active = t2x_selected && table_found && !sr_active;
      // The next frame's jitter ("FrameIndex" increments after this) into every slot: the upscaler's Halton phase once it drew this frame
      // and is ready, or T2x's sample offset of the frame's parity. The upscaler's history restarts after any frame it didn't draw (menus,
      // loading, just picked, a failed split), so that one is unjittered. The vanilla table goes back once neither runs.
      const uint32_t next_frame = frame_index + 1;
      std::array<float, 2> written_jitter = {NAN, NAN};
      if (sr_active)
      {
         written_jitter = {0.f, 0.f};
         const SRDrawLock sr = LockSRForDraw(device_data);
         // "LatchSRFrame" turned "has_drawn_sr" into "force_reset_sr"
         if (!device_data.force_reset_sr && sr.implementation && sr.implementation->IsReady(sr.instance_data))
         {
            const unsigned phase = next_frame % unsigned(GetSRJitterPhases(device_data, sr.instance_data));
            written_jitter = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
         }
      }
      else if (t2x_active)
      {
         const float shift = SMAAT2xFrames::JitterShift(int(next_frame & 1));
         written_jitter = {shift, shift};
      }
      if (sr_active || t2x_active)
      {
         g_jitter_table.Write(written_jitter);
      }
      else
      {
         g_jitter_table.Restore();
      }
      const DarkSoulsRemasteredGameDeviceData::FrameLatch latch = {.game_taa = game_taa, .sr_active = sr_active, .t2x_active = t2x_active};
      const bool t2x_was_active = gd.frame_latch.exchange(latch).t2x_active;
      // The mip bias of the upscalers at scale 1 (-1) while one runs, 0 under T2x (SMAA-T2X-7) and the game's TAA
      SetTextureMipLodBias(nullptr, device_data, (sr_active ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
      if (t2x_was_active && !t2x_active)
      {
         const std::unique_lock lock_smaa(gd.smaa_mutex);
         gd.t2x_frames.Release();
      }
      // Their inputs and the split's state go some presents after both stopped (the upscaler's output too), recreated when either runs
      if (sr_active || t2x_active)
      {
         gd.inactive_presents = 0;
      }
      else if (++gd.inactive_presents == INPUTS_RELEASE_PRESENTS)
      {
         {
            const std::unique_lock lock_split(gd.split_mutex);
            gd.split = {};
            gd.split_context = 0;
            gd.pending_splits.clear();
            gd.no_overwrite_buffers.clear();
            gd.sr_output = {};
         }
         const std::unique_lock lock_scene(gd.scene_mutex);
         gd.motion_vectors.texture = {};
         gd.motion_vectors_filled = false;
         gd.ReleaseSRInputs();
      }
      // FSR's masks go once nothing reads them (DLSS or XeSS picked, the toggle off, SR stopped); the next fill that writes them makes
      // them again. A pending split holds its own.
      {
         const std::unique_lock lock_scene(gd.scene_mutex);
         if (!IsReactiveMaskUsed(device_data))
         {
            gd.ReleaseReactiveMasks();
         }
         // XeGTAO's captures and scratch go while it's off or idle (the game's SSAO off, menus, loading), recreated at its next run
         if (gd.gtao.linearize_cb && (!g_gtao_enable || cb_luma_global_settings.FrameIndex - gd.gtao_frame > IDLE_RELEASE_FRAMES))
         {
            gd.gtao = {};
         }
#if DEVELOPMENT
         gd.written_jitters = {written_jitter, gd.written_jitters[0]};
#endif
      }
#if DEVELOPMENT
      gd.last_frame_smaa_runs = gd.smaa_runs.exchange(0);
      gd.last_frame_smaa_predicated_runs = gd.smaa_predicated_runs.exchange(0);
      gd.last_frame_jitter_latency = gd.jitter_latency.exchange(0);
      gd.last_frame_mv_fills = gd.mv_fills.exchange(0);
      gd.last_frame_t2x_resolves = gd.t2x_resolves.exchange(0);
      gd.last_frame_sr_cuts = gd.sr_cuts.exchange(0);
      gd.last_frame_sr_draws = gd.sr_draws.exchange(0);
      gd.last_frame_reactive_draws = gd.reactive_draws.exchange(0);
      gd.last_frame_hidden_ui_draws = gd.hidden_ui_draws.exchange(0);
      gd.last_frame_game_taa = (latch.game_taa ? 1 : 0);
      gd.last_frame_ssao_chain_runs = gd.ssao_chain_runs.exchange(0);
      gd.last_frame_gtao_runs = gd.gtao_runs.exchange(0);

      // Core's debug draw of the reactive mask (red) or, with "MV Debug View", the fill's motion vectors (absolute values in pixels)
      com_ptr<ID3D11Texture2D> motion_vectors;
      com_ptr<ID3D11Texture2D> reactive_mask;
      {
         const std::shared_lock lock_scene(gd.scene_mutex);
         motion_vectors = gd.motion_vectors.texture;
         reactive_mask = gd.reactive_mask.texture;
      }
      ID3D11Texture2D* debug_texture = nullptr;
      if (g_sr_reactive_debug_view && reactive_mask)
      {
         debug_texture = reactive_mask.get();
         debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::RedOnly;
         debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
      }
      else if (g_mv_debug_view && motion_vectors)
      {
         debug_texture = motion_vectors.get();
         debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace;
         debug_draw_options &= ~(uint32_t)DebugDrawTextureOptionsMask::RedOnly;
      }
      if (debug_texture)
      {
         D3D11_TEXTURE2D_DESC desc;
         debug_texture->GetDesc(&desc);
         debug_draw_auto_clear_texture = false;
         device_data.debug_draw_texture = debug_texture;
         device_data.debug_draw_texture_format = desc.Format;
         device_data.debug_draw_texture_size = {desc.Width, desc.Height, 1, 1};
      }
      else if (device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == motion_vectors.get() || device_data.debug_draw_texture.get() == reactive_mask.get()))
      {
         device_data.debug_draw_texture = nullptr;
      }
#endif
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& gd = GetGameDeviceData(device_data);
      // The game's SSAO chain (see "SSAO_LINEARIZE_HASH"), on its deferred context: XeGTAO captures its inputs at the linearize and the AO
      // passes, runs at the final upsample, and skips the chain while its last try worked. A failed try runs the whole chain next frame.
      if ((stages & reshade::api::shader_stage::compute) != 0)
      {
         const uint32_t compute_shader_hash = uint32_t(original_shader_hashes.compute_shaders[0]);
         const bool linearize = compute_shader_hash == SSAO_LINEARIZE_HASH;
         const bool render = compute_shader_hash == SSAO_RENDER_HASH;
         if (!linearize && !render && compute_shader_hash != SSAO_BLUR_UPSAMPLE_HASH && compute_shader_hash != SSAO_FINAL_UPSAMPLE_HASH)
            return DrawOrDispatchOverrideType::None;
#if DEVELOPMENT
         gd.ssao_chain_runs += (linearize ? 1 : 0);
#endif
         if (!g_gtao_enable)
            return DrawOrDispatchOverrideType::None;
         if (compute_shader_hash == SSAO_FINAL_UPSAMPLE_HASH)
         {
            const bool succeeded = RunXeGTAO(native_device, native_device_context, cmd_list_data, device_data);
            gd.gtao_succeeded = succeeded;
            if (!succeeded)
               return DrawOrDispatchOverrideType::None;
            updated_cbuffers = true;
#if DEVELOPMENT
            gd.gtao_runs++;
#endif
            return DrawOrDispatchOverrideType::Skip;
         }
         if (linearize || render)
         {
            // The five dispatches share one dynamic cb0, rewritten before each: this one's content is copied on the GPU, in order on this
            // context
            com_ptr<ID3D11Buffer> game_cb;
            native_device_context->CSGetConstantBuffers(0, 1, &game_cb);
            com_ptr<ID3D11ShaderResourceView> depth_srv;
            if (linearize)
            {
               native_device_context->CSGetShaderResources(0, 1, &depth_srv);
            }
            const std::unique_lock lock_scene(gd.scene_mutex);
            auto& captured_cb = (linearize ? gd.gtao.linearize_cb : gd.gtao.ssao_cb);
            bool captured = game_cb != nullptr;
            if (captured)
            {
               D3D11_BUFFER_DESC game_cb_desc;
               game_cb->GetDesc(&game_cb_desc);
               D3D11_BUFFER_DESC captured_cb_desc = {};
               if (captured_cb)
               {
                  captured_cb->GetDesc(&captured_cb_desc);
               }
               if (captured_cb_desc.ByteWidth != game_cb_desc.ByteWidth)
               {
                  captured_cb.reset();
                  const D3D11_BUFFER_DESC desc = {.ByteWidth = game_cb_desc.ByteWidth, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
                  captured = SUCCEEDED(native_device->CreateBuffer(&desc, nullptr, &captured_cb));
               }
            }
            if (captured)
            {
               native_device_context->CopyResource(captured_cb.get(), game_cb.get());
            }
            if (linearize)
            {
               D3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc = {};
               if (depth_srv)
               {
                  depth_srv->GetDesc(&depth_srv_desc);
               }
               captured = captured && depth_srv_desc.Format == DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
               gd.gtao.depth_srv = (captured ? depth_srv : nullptr);
               gd.gtao.linearize_captured = captured;
               gd.gtao.ssao_captured = false;
               gd.gtao_frame = cb_luma_global_settings.FrameIndex;
            }
            else
            {
               // Either AO pass' FOV term holds; the second copy runs last
               gd.gtao.ssao_captured = gd.gtao.ssao_captured || captured;
            }
         }
         // Only while XeGTAO can still run at the final upsample: a shader reload would otherwise leave the AO texture stale
         if (!gd.gtao_succeeded)
            return DrawOrDispatchOverrideType::None;
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         return (HasXeGTAOShaders(device_data) ? DrawOrDispatchOverrideType::Skip : DrawOrDispatchOverrideType::None);
      }

      if ((stages & reshade::api::shader_stage::vertex) == 0)
         return DrawOrDispatchOverrideType::None;
      const uint32_t pixel_shader_hash = uint32_t(original_shader_hashes.pixel_shaders[0]);

      // Every draw, the depth prepass' pixel shader-less ones too (they hold the scene depth)
      const bool scene_draw = OnSceneDraw(native_device, native_device_context, device_data, pixel_shader_hash);
      if ((stages & reshade::api::shader_stage::pixel) == 0)
         return DrawOrDispatchOverrideType::None;

      if (pixel_shader_hash == VIDEO_HASH)
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         if (rtv)
         {
            com_ptr<ID3D11Resource> target;
            rtv->GetResource(&target);
            const std::unique_lock lock_scene(gd.scene_mutex);
            gd.video_target = std::move(target);
         }
      }
      // Hide Gameplay UI: the UI shaders' draws into the frame (the canvas, at the output resolution), not into offscreen targets
      // (UIV-HUI-5) nor the movie's quad
      else if (g_hide_ui && (pixel_shader_hash == TEXTURED_UI_HASH || canvas_saturated_pixel_shaders.contains(pixel_shader_hash)))
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         bool movie = false;
         if (pixel_shader_hash == TEXTURED_UI_HASH)
         {
            com_ptr<ID3D11ShaderResourceView> srv;
            native_device_context->PSGetShaderResources(0, 1, &srv);
            if (srv)
            {
               com_ptr<ID3D11Resource> source;
               srv->GetResource(&source);
               const std::shared_lock lock_scene(gd.scene_mutex);
               movie = source == gd.video_target;
            }
         }
         if (!movie && rtv && GetViewTextureSize(rtv.get()) == uint2{uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)})
         {
#if DEVELOPMENT
            gd.hidden_ui_draws++;
#endif
            return DrawOrDispatchOverrideType::Skip;
         }
      }

      const bool can_redraw = original_draw_dispatch_func && *original_draw_dispatch_func;
      // The particles write FSR's and Luma TAA's masks (scene draws, jittered by the game like the color)
      if (scene_draw && can_redraw && particle_pixel_shaders.contains(pixel_shader_hash) && IsReactiveMaskUsed(device_data) &&
          DrawWithReactiveMask(native_device, native_device_context, cmd_list_data, device_data, pixel_shader_hash, *original_draw_dispatch_func))
         return DrawOrDispatchOverrideType::Replaced;
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;

      // The post start (D-5): the first of these in the frame, whichever the game's AA mode
      if (const bool taa_resolve = (pixel_shader_hash == TAA_RESOLVE_HASH); taa_resolve || pixel_shader_hash == DOF_DOWNSAMPLE_HASH || pixel_shader_hash == MOTION_VECTOR_BUILDER_HASH)
      {
         {
            const std::unique_lock lock_scene(gd.scene_mutex);
            if (std::exchange(gd.post_start_frame, frame_index) != frame_index)
            {
               gd.motion_vectors_filled = false;
               // The scene rendered this frame: Core's SR indicator shows only then
               device_data.has_drawn_main_post_processing = true;
            }
         }
         if (taa_resolve && gd.game_taa_frame.exchange(frame_index) != frame_index)
            return DrawTAAResolve(native_device, native_device_context, cmd_list_data, device_data, updated_cbuffers, original_draw_dispatch_func);
         return DrawOrDispatchOverrideType::None;
      }

      // The tonemap: run it, then SMAA or RCAS on its target. Before any "is_custom_pass" gate: the replaced tonemap is a custom pass. Any context
      // (the game records it on a deferred one).
      if (shader_hashes_Tonemap.Contains(pixel_shader_hash, reshade::api::shader_stage::pixel))
      {
         // The chain's idle release runs here rather than at present, as the chain records on deferred contexts
         {
            const std::unique_lock lock_smaa(gd.smaa_mutex);
            if (gd.smaa_input_texture && frame_index - gd.smaa_frame > IDLE_RELEASE_FRAMES)
            {
               gd.smaa_input_texture.reset();
               gd.smaa_input_srv.reset();
               gd.smaa_predication = {};
               ReleaseSMAAIntermediates(device_data);
            }
            gd.t2x_frames.ReleaseIfIdle(frame_index, IDLE_RELEASE_FRAMES);
            if (gd.smaa_output.texture && frame_index - gd.rcas_frame > IDLE_RELEASE_FRAMES)
            {
               gd.smaa_output = {};
            }
         }

         // FSR's exposure, for the frame after this one's upscaler split
         if (gd.sr_split_frame == frame_index && device_data.sr_type == SR::Type::FSR)
         {
            WriteSRExposure(native_device, native_device_context, cmd_list_data, device_data, pixel_shader_hash);
         }

         // SMAA replaces the game's FXAA (or none), and T2x the game's TAA where the resolve was bypassed: not after the upscaler's split,
         // nor after the game's TAA resolve this frame (both record before the tonemap, on the same command list)
         const bool sr_antialiased = gd.sr_split_frame == frame_index;
         const DarkSoulsRemasteredGameDeviceData::ResolveBypass resolve_bypass = gd.resolve_bypass;
         const bool bypassed = resolve_bypass.frame == frame_index;
         const bool smaa = g_smaa_enable && !sr_antialiased && (gd.game_taa_frame != frame_index || bypassed);
         const int t2x_phase = ((smaa && bypassed) ? resolve_bypass.t2x_phase : -1);
         // RCAS without SMAA follows the frame's last anti-aliasing pass: FXAA's draw where it ran the frame before (see "FXAA_HASH"),
         // else this one (the game's TAA and Off modes)
         const bool rcas_alone = !smaa && !sr_antialiased && g_rcas_sharpness > 0.f && gd.fxaa_frame != frame_index - 1;
         const bool redraw = (smaa || rcas_alone) && can_redraw;
         bool antialiased = false;
         if (redraw)
         {
            com_ptr<ID3D11RenderTargetView> rtv;
            native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
            // Returning Replaced skips Core's per-pass SetLumaConstantBuffers: upload them here or the draw reads last frame's values
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
            updated_cbuffers = true;
            (*original_draw_dispatch_func)();
            if (rtv)
            {
               // One state save and restore around the whole chain (its passes bind their own); the compute state for the predication
               DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
               DrawStateStack<DrawStateStackType::Compute> compute_state;
               graphics_state.Cache(native_device_context, device_data.uav_max_count);
               compute_state.Cache(native_device_context, device_data.uav_max_count);
               antialiased = RunPostTonemapAA(native_device, native_device_context, cmd_list_data, device_data, rtv.get(), smaa, t2x_phase);
               compute_state.Restore(native_device_context);
               graphics_state.Restore(native_device_context);
            }
         }
         gd.scene_antialiased = antialiased;
         return (redraw ? DrawOrDispatchOverrideType::Replaced : DrawOrDispatchOverrideType::None);
      }

      if (pixel_shader_hash == FXAA_HASH)
      {
         gd.fxaa_frame = frame_index;
         // SMAA antialiased this frame's tonemap output (FXAA's input): FXAA becomes a copy of it onto the canvas
         if (gd.scene_antialiased.exchange(false))
         {
            com_ptr<ID3D11ShaderResourceView> srv;
            com_ptr<ID3D11RenderTargetView> rtv;
            native_device_context->PSGetShaderResources(0, 1, &srv);
            native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
            if (srv && rtv)
            {
               com_ptr<ID3D11Resource> source;
               com_ptr<ID3D11Resource> target;
               srv->GetResource(&source);
               rtv->GetResource(&target);
               uint4 source_size = {};
               uint4 target_size = {};
               DXGI_FORMAT source_format = DXGI_FORMAT_UNKNOWN;
               DXGI_FORMAT target_format = DXGI_FORMAT_UNKNOWN;
               GetResourceInfo(source.get(), source_size, source_format);
               GetResourceInfo(target.get(), target_size, target_format);
               const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
               // CopyResource needs two resources of one format and size; only at the output resolution
               if (source.get() != target.get() && source_format != DXGI_FORMAT_UNKNOWN && source_format == target_format && source_size == target_size && uint2{source_size.x, source_size.y} == output_size)
               {
                  native_device_context->CopyResource(target.get(), source.get());
                  return DrawOrDispatchOverrideType::Replaced;
               }
            }
         }
         // RCAS without SMAA: after the game's FXAA, on the canvas
         else if (g_rcas_sharpness > 0.f && can_redraw)
         {
            com_ptr<ID3D11RenderTargetView> rtv;
            native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
            (*original_draw_dispatch_func)();
            if (rtv)
            {
               DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
               graphics_state.Cache(native_device_context, device_data.uav_max_count);
               RunPostTonemapAA(native_device, native_device_context, cmd_list_data, device_data, rtv.get(), false, -1);
               graphics_state.Restore(native_device_context);
            }
            return DrawOrDispatchOverrideType::Replaced;
         }
      }

      return DrawOrDispatchOverrideType::None;
   }

   void LoadConfigs() override
   {
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "XeGTAOEnable", g_gtao_enable);
      reshade::get_config_value(nullptr, NAME, "GTVBAOEnable", g_gtvbao_enable);
#if DEVELOPMENT
      reshade::get_config_value(nullptr, NAME, "SMAAPredication", g_smaa_predication);
#endif
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", gs.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", gs.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;
      ImGui::SeparatorText("Anti-Aliasing");
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: shown off, the saved choice is kept
      const auto latch = GetGameDeviceData(device_data).frame_latch.load();
      const bool sr_active = latch.sr_active;
      if (device_data.has_drawn_main_post_processing_previous && !latch.game_taa && (device_data.sr_type != SR::Type::None || (g_smaa_enable && g_smaa_t2x)))
      {
         ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "Anti-Aliasing is set to FXAA or Off in the game's options: DLAA, FSR, XeSS, Luma TAA and SMAA T2x need it set to TAA.");
      }
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Replaces the game's FXAA with SMAA (Anti-Aliasing set to FXAA or Off in the game's options; the game's TAA is kept unless SMAA T2x is on). Not used with DLSS/FSR/XeSS or Luma TAA.", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable || sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Replaces the game's TAA: needs Anti-Aliasing set to TAA in the game's options. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(sr_active);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      ImGui::EndDisabled();
#if DEVELOPMENT
      DrawSettingCheckbox("SMAA Predication", "SMAAPredication", &g_smaa_predication, true, "Finds edges by geometry (plane deviation of the R24 scene depth) as well as by color.");
      ImGui::Combo("SMAA Debug View", &g_smaa_debug_view, "Off\0Edges\0Predication\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Replaces the frame with SMAA's edges (red = horizontal, green = vertical) or the predication edge-ness (red). Not saved.");
      }
#endif

      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f,
         "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");
      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &gs.ColorGradingIntensity, gs_def.ColorGradingIntensity, 0.f, 1.f,
         "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      ImGui::SeparatorText("Bloom");
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &gs.BloomIntensity, gs_def.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

      ImGui::SeparatorText("Ambient Occlusion");
      DrawSettingCheckbox("XeGTAO Enable", "XeGTAOEnable", &g_gtao_enable, true, "Replaces the game's SSAO with XeGTAO (cleaner, more accurate ambient occlusion; requires Ambient Occlusion enabled in the game's options).");
      DrawSettingCheckbox("GT-VBAO Enable", "GTVBAOEnable", &g_gtvbao_enable, false, "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.", !g_gtao_enable, false);
#if DEVELOPMENT
      ImGui::BeginDisabled(!g_gtao_enable);
      ImGui::SliderFloat("GTAO Final Value Power", &g_gtao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Midtone darkness of the occlusion (1.5 = default, calibrated against the game's SSAO; 2.2 = Intel default). Not saved.");
      }
      ImGui::SliderFloat("GT-VBAO Final Value Power", &g_gtvbao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("GT-VBAO's darkness dial, in place of the one above while GT-VBAO Enable is on. Not saved.");
      }
      ImGui::SliderFloat("GTAO Radius Override", &g_gtao_radius_override, 0.f, 5.f, "%.3f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Radius in world units at 8 units of view depth, scaled with depth (0 = the shader's EFFECT_RADIUS). Not saved.");
      }
      ImGui::Combo("GTAO Debug View", &g_gtao_debug_view, "Off\0Depth gradient\0Normals\0AO x8\0Edges\0");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Written to the game's AO texture, so it shows through the forward pass' lighting. Not saved.");
      }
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
      ImGui::Checkbox("MV Debug View", &g_mv_debug_view);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Shows the motion vectors' absolute value in pixels instead of the frame.");
      }
      ImGui::Combo("MV Source", &g_mv_source, "Full\0Camera Only\0Object Only\0None\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Which motion the fill writes: the game's object motion where it has some, camera reprojection elsewhere. Not saved.");
      }
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("FSR's and Luma TAA's reactive and transparency & composition masks from the particles. Not saved.");
      }
      ImGui::SliderFloat("Reactive Scale", &g_sr_reactive_scale, 0.f, 4.f, "%.2f");
      ImGui::SliderFloat("Reactive Threshold", &g_sr_reactive_threshold, 0.f, 1.f, "%.2f");
      ImGui::Checkbox("Reactive Mask Debug View", &g_sr_reactive_debug_view);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Shows the reactive mask (red) instead of the frame, while FSR or Luma TAA runs. Not saved.");
      }
      ImGui::TextDisabled("Reactive draws %u", GetGameDeviceData(device_data).last_frame_reactive_draws);
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Dark Souls Remastered\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, and replaces the game's FXAA with SMAA (with T2x) and its SSAO with XeGTAO or GT-VBAO.\n"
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
   static bool events_registered = false;
   if (ul_reason_for_call == DLL_PROCESS_DETACH && events_registered)
   {
      DarkSoulsRemastered::SetEvents(false);
      events_registered = false;
   }
   // The game keeps running without the addon: its vanilla jitter table back
   if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      g_jitter_table.Restore();
   }
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      Globals::SetGlobals(PROJECT_NAME, "Dark Souls Remastered Luma mod", "", 1);

      // The tonemap variants share "Fil_HDR_0x########.ps_5_0.hlsl", compiled once per hash with "_<HASH>" defined
      for (const uint32_t tonemap_hash : {TONEMAP_PBL_COLADJ_HASH, TONEMAP_PBL_HASH, TONEMAP_MENU_HASH, TONEMAP_COLADJ_HASH, TONEMAP_PLAIN_HASH})
      {
         redirected_shader_hashes["Fil_HDR"].emplace(Shader::Hash_NumToStr(tonemap_hash));
      }

      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      // The 4K BGRA8 tonemap canvas (and FXAA's copy of it) that the UI and the present read. RGBA8 stays: the 4K SSAO target
      // (0xB4DB25CF u0) would pass the size filters.
      texture_upgrade_formats = {
         reshade::api::format::b8g8r8a8_unorm,
         reshade::api::format::b8g8r8a8_unorm_srgb,
         reshade::api::format::b8g8r8a8_typeless,
      };
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio;
      // The jittered scene's mip bias (see "OnPresent")
      enable_samplers_upgrade = true;

      game = new DarkSoulsRemastered();
   }

   const BOOL core_loaded = CoreMain(hModule, ul_reason_for_call, lpReserved);
   // The split's events (see "SetEvents"), once ReShade registered the addon
   if (ul_reason_for_call == DLL_PROCESS_ATTACH && core_loaded)
   {
      DarkSoulsRemastered::SetEvents(true);
      events_registered = true;
   }

   return TRUE;
}
