// Medal of Honor: Airborne Luma HDR mod. UE3 (2007), 32-bit, D3D9 run as D3D11 through dgVoodoo2.
// Every hash is a dgVoodoo translation and changes per wrapper build: keyed for 2.87.3 (ps_5_0; 2.87.5 and 2.87.6 emit the same)
// and 2.81.3 (ps_4_0). Any other build needs a re-dump.
// The post chain is fp16 with the scene's linear depth in alpha. The game has no motion vectors or jitter of its own: the upscalers'
// are built by patched shaders (see "MotionVectorPatches.h") and Core's "SceneMotionVectors".
// One of two final color passes ends the frame (with DoF on: DoF composite, bloom, grade and output gamma) into an 8 bit canvas the
// HUD blends onto. Its two saturate()s clip 19.4% of a bright frame, which the extended HDR grade keeps.

// No DEVELOPMENT auto-debugger MessageBox on DLL attach: it's invisible under borderless and fullscreen and blocks the loader
// (ReShade times out the addon load, error 1114), as in BL2 and TW2 under dgVoodoo.
#define DISABLE_AUTO_DEBUGGER 1
// Core's "SceneMotionVectors" patches the shaders from their creation bytecode (the patch context)
#define LUMA_PATCH_BYTECODE_SYNC 1

#define GAME_MEDAL_OF_HONOR_AIRBORNE 1

#define ENABLE_NGX 0 // NGX is x64-only and the game is 32-bit: DLSS, FSR and XeSS run in the SR bridge's x64 helper
#define ENABLE_FIDELITY_SK 0
#define GEOMETRY_SHADER_SUPPORT 0
// The game ships no AA at all (no option, no post AA pass in the dump, sampleCount 1 everywhere), so SMAA adds
// rather than replaces. Core auto-registers the 6 "SMAA ..." passes from "Luma_SMAA_impl.hlsl".
#define ENABLE_SMAA 1
// SMAA's area texture without the U-shape smoothing (see "SMAA_AreaTex_SharpU.h")
#define SMAA_SMOOTH_U_SHAPES 0
#define ENABLE_RCAS 1
// Luma's multi-scale HDR bloom pyramid replaces the game's quarter-res bright-pass glow, which the replaced gather then stops
// writing. Core auto-registers the 4 "Bloom ..." passes from "Luma_Bloom_impl.hlsl".
#define ENABLE_BLOOM 1
// SMAA runs after the final grade, before the HUD draws on the canvas, through the post-draw callback; the motion vector draws
// redraw the game's through it too. Outside DEVELOPMENT only this define makes "original_draw_dispatch_func" non-null; without it
// the callback never fires.
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// A "Super Resolution" choice next to the SR bridge's DLSS, FSR and XeSS, drawn in process on any GPU
#define ENABLE_LUMA_TAA 1

#include "..\..\Core\core.hpp"
#include "MotionVectorPatches.h"
#include "..\..\Core\includes\patched_draws.h"
#include <shellapi.h> // ShellExecuteA for About links (system() hangs the render thread in exclusive fullscreen)

// The two shaders that can end the frame, both replaced; "bAllowDepthOfField" in MOHASettings.ini picks which one.
// Separate register maps, hence two replacements: missing one puts gamma-encoded SDR into the scRGB swapchain.
static constexpr uint32_t kUberPostHash = 0xB9548800;        // UberPost_0xB9548800.ps_5_0.hlsl
static constexpr uint32_t kGammaCorrectionHash = 0x52B868E0; // GammaCorrection_0x52B868E0.ps_5_0.hlsl

// UE3 DOFAndBloomGather, REPLACED: it writes the game's bloom and its DoF blur summed into one quarter-res target, so only this
// shader can switch the vanilla glow off (anything downstream takes DoF with it).
static constexpr uint32_t kDofBloomGatherHash = 0x33BD72CF;

// The same four passes under dgVoodoo 2.81.3, which emits ps_4_0 and therefore different hashes. Dump-verified as
// signature-identical (same interpolators, t/s registers, cb4 rows), so replacements and slot captures are shared.
static constexpr uint32_t kUberPostHash_v281 = 0x32F77C2B;
static constexpr uint32_t kGammaCorrectionHash_v281 = 0x1B319406;
static constexpr uint32_t kDofBloomGatherHash_v281 = 0x4146E600;

// UE3's camera motion blur (5 taps along the depth reprojection), drawn into the scene before the first person weapon's depth clear,
// so before the upscaler's scene end: held back and replayed after the upscaler (see "ReplayMotionBlur"). 2.87.3 ps_5_0, 2.81.3 ps_4_0.
static constexpr uint32_t kMotionBlurHash = 0x57D9358C;
static constexpr uint32_t kMotionBlurHash_v281 = 0x0F1082B0;

// Luma bloom pyramid mip 0 for the grade replacements; clear of t0 (scene) and t1 (blur), the only slots they declare.
static constexpr uint32_t kLumaBloomSlot = 6;
// One sigma per mip, count taken FROM the array so the two cannot drift (MELE). BL2's set with the LAST octave
// halved: unhalved it spans ~16.6 px at 4K vs the engine's ~13.5 px widest kernel, and reads as haze.
static float g_bloom_sigmas[] = {1.5f, 2.f, 2.f, 2.f, 1.f, 0.5f};
static constexpr int kBloomNMips = (int)std::size(g_bloom_sigmas);

// SMAA's, the T2x frames' and the reactive masks' resources go after this many presents without their pass (the upscaler
// antialiasing, SMAA off): ~10 s at 60 fps, so loading screens and menus between scenes don't recreate them each time (ME1's)
static constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

// User settings, persisted in the "NAME" config section ("LoadConfigs") unless noted otherwise.
static bool g_hide_ui = false; // hide the game's HUD (for clean screenshots); session-only, never persisted
#if ENABLE_SMAA
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false;             // SMAA T2x: a two phase jitter and the previous frame, through the upscalers' motion vectors
static bool g_smaa_predication = true;      // predicate SMAA on geometry, using the depth in the scene buffer's alpha
static float g_smaa_pred_tolerance = 0.02f; // plane deviation counted as a full edge, as a fraction of view depth
// RCAS on the SMAA or upscaler output, opt-in (BL2/TW2): how much sharpening is wanted is a preference, not a target. At 0 the
// pass doesn't run and its full resolution intermediates are never allocated.
static float g_rcas_sharpness = 0.f;
#if DEVELOPMENT
// Calibration aid: predication's effect is the ABSENCE of smearing, which the eye misjudges (worse in motion), so judge the mask.
static bool g_smaa_pred_debug = false; // show the predication mask instead of the antialiased frame
#endif
#endif

// Luma HDR bloom. Mirrored into GameSettings.LumaBloomEnable, which both the grade (composite) and the replaced gather (stops
// writing the vanilla glow) read, so this one switch swaps one bloom for the other.
static bool g_luma_bloom_enable = true;
// The raw slider, driving the Luma pyramid only (the vanilla glow shares a buffer with the DoF blur, see the blur term in
// "Luma_MOHA_Tonemap.hlsl"). GameSettings.BloomIntensity is derived from it in "OnPresent", its sole writer.
static float g_bloom_intensity = 1.f;

#if DEVELOPMENT
static bool g_mv_enable = false;       // Motion vectors without an upscaler
static bool g_mv_debug_view = false;   // Core's debug draw of the motion vector target
static bool g_mv_force_jitter = false; // The projection jitter without an upscaler
#else
static constexpr bool g_mv_enable = false;
static constexpr bool g_mv_force_jitter = false;
#endif
// The reactive mask (FSR and Luma TAA): the alpha blended draws' reactivity, scaled (AMD's default 1); under the threshold 0, over
// it 0.9 (ME1's, tuned in game there: a lower one shakes static glows)
static constexpr float g_sr_reactive_scale = 1.f;
static constexpr float g_sr_reactive_threshold = 0.5f;
#if DEVELOPMENT
static bool g_sr_reactive_enable = true;
static bool g_sr_reactive_debug_view = false;
#else
static constexpr bool g_sr_reactive_enable = true;
#endif
#if DEVELOPMENT
static bool g_dof_history_enable = true; // Under DLSS/FSR, the gather's DoF amount from its history (see "DrawDOFHistory")
#else
static constexpr bool g_dof_history_enable = true;
#endif

struct MedalOfHonorAirborneGameDeviceData final : public GameDeviceData
{
   // Wrapper-build telemetry: an unkeyed dgVoodoo build fails SILENTLY (format-keyed upgrades still fire: fp16
   // canvas, no replacements). Latched across frames, reported once after warmup (OnPresent).
   bool ever_matched_final_pass = false;
   uint32_t frames_presented = 0; // stops counting at the warmup frame, which is when the check runs
   // The canvas the final color pass wrote into this frame, captured from its bound RTV. Consumed by Hide UI
   // (see OnDrawOrDispatch) and by the SMAA hook. Released every Present.
   ComPtr<ID3D11Resource> canvas_res;

   // Core's DrawBloom mip 0, AddRef'd into this by "DrawBloom" (the pyramid itself is Core's, released with the swapchain).
   // Rebuilt every frame the feature is on.
   ComPtr<ID3D11ShaderResourceView> srv_luma_bloom;

   // The scene buffer captured from t0 of the hooked final pass. Its ALPHA carries linear depth, which is what
   // SMAA predication reads. Released every Present.
   ComPtr<ID3D11ShaderResourceView> srv_scene;

#if ENABLE_SMAA
   // ---- SMAA (TW2/BL2 shape, see RunPostFinalGradeSMAA) ----
   // Canvas size every resource below was created for. A change releases them all at once (RunPostFinalGradeSMAA);
   // each is then recreated on first use, so no resource tracks a size of its own.
   uint32_t smaa_w = 0, smaa_h = 0;
   uint32_t smaa_idle_frames = 0; // Presents since SMAA last ran
   // Metrics CB (b1, "CB::SmaaMetrics"), written each frame.
   com_ptr<ID3D11Buffer> cb_smaa_metrics;
   // SRV-readable snapshot of the canvas; the chain writes the canvas, so it must sample this copy instead.
   ComPtr<ID3D11Texture2D> tex_input;
   ComPtr<ID3D11ShaderResourceView> srv_input;
   // Its linear-light decode, for the neighborhood blend.
   ComPtr<ID3D11Texture2D> tex_input_linear;
   ComPtr<ID3D11UnorderedAccessView> uav_input_linear;
   ComPtr<ID3D11ShaderResourceView> srv_input_linear;

   void ReleaseLinearInputScratch()
   {
      uav_input_linear.reset();
      srv_input_linear.reset();
      tex_input_linear.reset();
   }

   // SMAA predication: srv_scene's alpha turned into an edge-ness mask by the depth-extract CS.
   com_ptr<ID3D11Buffer> cb_pred;
   ComPtr<ID3D11Texture2D> tex_pred;
   ComPtr<ID3D11UnorderedAccessView> uav_pred;
   ComPtr<ID3D11ShaderResourceView> srv_pred;

   void ReleasePredicationScratch()
   {
      uav_pred.reset();
      srv_pred.reset();
      tex_pred.reset();
   }

   // RCAS. The intermediate exists ONLY while sharpening is on: with the slider at 0 the SMAA chain renders
   // straight into the canvas, which saves both this full-resolution copy and a write-back.
   ComPtr<ID3D11Texture2D> tex_smaa_out;
   ComPtr<ID3D11RenderTargetView> tex_smaa_out_rtv;
   ComPtr<ID3D11ShaderResourceView> tex_smaa_out_srv;

   void ReleaseSharpenScratch()
   {
      tex_smaa_out_rtv.reset();
      tex_smaa_out_srv.reset();
      tex_smaa_out.reset();
   }

   // Turning the feature off must give the address space back: MOHA.exe is not large-address-aware (2 GB) and these
   // two copies alone are ~132 MB at 4K, with Core's own SMAA intermediates on top.
   void ReleaseSMAAScratch()
   {
      srv_input.reset();
      tex_input.reset();
      ReleaseLinearInputScratch();
      ReleasePredicationScratch();
      ReleaseSharpenScratch();
   }
#endif

   // The engine's own per-area bloom scale ("TrackBloomScale"), read back from the gather's cb4 without stalling the GPU: each
   // draw's copy goes into a ring of staging buffers and the copy made two frames earlier is mapped without waiting. Negative
   // (the neutral fallback) until the first successful readback.
   static constexpr uint32_t kBloomCBSlots = 3;
   ComPtr<ID3D11Buffer> bloom_cb_staging[kBloomCBSlots];
   uint32_t bloom_cb_bytes = 0;
   uint32_t bloom_cb_writes = 0;
   float bloom_scale_live = -1.f;
   bool bloom_scale_captured_this_frame = false; // one ring advance per frame, re-armed at Present

   // ---- DLAA / FSR Native AA (Core's "SceneMotionVectors", one per-draw buffer: dgVoodoo's vc4) ----
   // DLSS and FSR run in the x64 helper of Core's SR bridge (the game is 32-bit, see "SRBridge.h").
   // "IsSRActive", taken at present: Core's "Super Resolution" selection changes after it, mid frame for the draws
   bool sr_active = false;
   // The upscaler's output goes back into the scene without its alpha (the post passes' linear depth), drawn from this view of it
   com_ptr<ID3D11BlendState> sr_rgb_blend_state;
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;

   // Motion vectors and jitter this frame (an upscaler, SMAA T2x or the DEV toggle, set at present) and their state machine (Core's)
   SceneMotionVectors::State mv;
   bool mv_filled = false;         // The fill wrote this frame's motion vectors (reset at present)
   float sr_vert_fov = 1.0471976f; // FSR's vertical FOV (radians): the last camera's, 60 degrees until one is seen
   // The upscalers' near and far (game units): the last camera's with a usable projection, Core's defaults until one is seen
   float sr_near_plane = SR::SuperResolutionImpl::DrawData{}.near_plane;
   float sr_far_plane = SR::SuperResolutionImpl::DrawData{}.far_plane;
   com_ptr<ID3D11ShaderResourceView> mv_scene_srv; // The fill's view of the scene, kept while the scene is the same resource
   // The copy of the scene the first post pass reads (UE3 resolves the scene surface into a texture), null if it reads none. The
   // upscaler's output goes into the copy only, unless the pass also reads the scene or the copy is not render target bindable.
   com_ptr<ID3D11Resource> mv_scene_copy;
   com_ptr<ID3D11RenderTargetView> mv_scene_copy_rtv;
   bool mv_scene_read_by_end = false; // The first post pass reads the scene itself
   // SMAA T2x (see "RunPostFinalGradeSMAA"), set at present for the whole frame like "sr_active". The scene jitters only after a
   // frame the resolve ran. The phase is chosen when the scene opens, -1 if it didn't jitter.
   bool t2x_active = false;
   int t2x_phase = -1;
   SMAAT2xFrames t2x_frames;

   // The game's motion blur draw, held back while the upscaler runs (it would get a blurred scene) and replayed after it (see
   // "ReplayMotionBlur"): its state, and copies of its constant, vertex and index buffers (the game rewrites them before the replay)
   struct DeferredMotionBlur
   {
      bool pending = false;
      bool depth_cleared = false; // The scene depth was cleared after it (the first person weapon's pass): the depth test masks the weapon
      com_ptr<ID3D11VertexShader> vertex_shader;
      com_ptr<ID3D11PixelShader> pixel_shader;
      com_ptr<ID3D11InputLayout> input_layout;
      D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
      com_ptr<ID3D11Buffer> vertex_buffer;
      UINT vertex_stride = 0, vertex_offset = 0;
      com_ptr<ID3D11Buffer> index_buffer;
      DXGI_FORMAT index_format = DXGI_FORMAT_UNKNOWN;
      UINT index_offset = 0;
      static constexpr UINT constant_slots = 6; // dgVoodoo binds b0-b5
      com_ptr<ID3D11Buffer> vertex_constants[constant_slots];
      com_ptr<ID3D11Buffer> pixel_constants[constant_slots];
      com_ptr<ID3D11SamplerState> sampler;
      com_ptr<ID3D11BlendState> blend_state;
      FLOAT blend_factor[4] = {};
      UINT sample_mask = UINT_MAX;
      com_ptr<ID3D11RasterizerState> rasterizer_state;
      D3D11_VIEWPORT viewport = {};
      D3D11_SHADER_RESOURCE_VIEW_DESC source_view_desc = {};
      DrawDispatchData draw;
      com_ptr<ID3D11DepthStencilView> scene_dsv; // The motion vector draws' accepted depth view ("SceneMotionVectors::State::accepted_dsv")
      // The replay's input: the upscaled scene, copied (the replay writes it)
      com_ptr<ID3D11Texture2D> source;
      com_ptr<ID3D11ShaderResourceView> source_srv;
      com_ptr<ID3D11DepthStencilState> depth_stencil_state;
      // The weapon's mask for the blur's taps (t1, read by "MotionBlur_0x57D9358C.ps_5_0.hlsl"): a copy of the scene depth after
      // the weapon's depth clear, below 1 on the weapon only
      com_ptr<ID3D11Texture2D> weapon_depth;
      com_ptr<ID3D11ShaderResourceView> weapon_depth_srv;
   };
   DeferredMotionBlur mv_motion_blur;

   // The gather's DoF amount per scene pixel accumulated over frames (see "DrawDOFHistory"): last frame's is read, the other written
   com_ptr<ID3D11ShaderResourceView> dof_history_srvs[2]; // The views hold the textures
   com_ptr<ID3D11UnorderedAccessView> dof_history_uavs[2];
   uint2 dof_history_size = {}; // Zero while released
   uint32_t dof_history_index = 0;
   bool dof_history_drawn = false; // This frame
   bool dof_history_valid = false; // Drawn last frame (taken at present)
   com_ptr<ID3D11Buffer> dof_history_buffer;
   void ReleaseDOFHistory()
   {
      for (size_t i = 0; i < std::size(dof_history_srvs); i++)
      {
         dof_history_srvs[i].reset();
         dof_history_uavs[i].reset();
      }
      dof_history_size = {};
   }

#if DEVELOPMENT
   // The frame's "ReplayMotionBlur"s, and those with the weapon masked out; the last complete frame's for the MCP
   uint32_t motion_blur_replays = 0, motion_blur_masked = 0;
   uint32_t last_motion_blur_replays = 0, last_motion_blur_masked = 0;
#endif
};

class MedalOfHonorAirborne final : public Game
{
   // Pass identity by shader hash, folding both supported dgVoodoo builds (2.87.3 ps_5_0 + 2.81.3 ps_4_0).
   // Same shape as the two sibling ports on this wrapper (TW2 ContainsPixelShader/IsTonemap, BL2 IsBL2Tonemap).
   static bool ContainsPixelShader(const ShaderHashesList<OneShaderPerPipeline>& shader_hashes, uint32_t hash, uint32_t hash_v281)
   {
      return shader_hashes.Contains(hash, reshade::api::shader_stage::pixel) || shader_hashes.Contains(hash_v281, reshade::api::shader_stage::pixel);
   }

   static bool IsDofBloomGather(const ShaderHashesList<OneShaderPerPipeline>& hashes)
   {
      return ContainsPixelShader(hashes, kDofBloomGatherHash, kDofBloomGatherHash_v281);
   }

   // Exactly one of the two runs per frame, decided by the game's DoF setting (see the hash declarations).
   static bool IsFinalColorPass(const ShaderHashesList<OneShaderPerPipeline>& hashes)
   {
      return ContainsPixelShader(hashes, kUberPostHash, kUberPostHash_v281) || ContainsPixelShader(hashes, kGammaCorrectionHash, kGammaCorrectionHash_v281);
   }

   static MedalOfHonorAirborneGameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<MedalOfHonorAirborneGameDeviceData*>(device_data.game);
   }
   static const MedalOfHonorAirborneGameDeviceData& GetGameDeviceData(const DeviceData& device_data)
   {
      return *static_cast<const MedalOfHonorAirborneGameDeviceData*>(device_data.game);
   }

   // The SMAA snapshot must pass the canvas' live format: CopyResource requires source and destination formats
   // to match.
   static bool CreateDefaultTex(ID3D11Device* device, uint32_t w, uint32_t h, UINT bind_flags, ComPtr<ID3D11Texture2D>& out, DXGI_FORMAT format)
   {
      out.reset();
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = w;
      td.Height = h;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = format;
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = bind_flags;
      return SUCCEEDED(device->CreateTexture2D(&td, nullptr, out.put()));
   }

   // Follows the artist's per-area bloom: UE3 authors Bloom_Scale per PostProcessVolume and the gather gets it in cb4[10].x.
   // Ported from MELE. The threshold is a literal 1.0 in the shader. Leaves "bloom_scale_live" alone while there is nothing to
   // read yet (fresh ring, failed allocation, or a slot still in flight); two frames of latency is nothing against an area's
   // bloom scale.
   static void TrackBloomScale(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, MedalOfHonorAirborneGameDeviceData* gd)
   {
      constexpr uint32_t kBloomScaleRow = 10;
      ComPtr<ID3D11Buffer> cb;
      native_device_context->PSGetConstantBuffers(4, 1, cb.put());
      if (!cb)
         return;
      D3D11_BUFFER_DESC bd = {};
      cb->GetDesc(&bd);
      if (bd.ByteWidth < (kBloomScaleRow + 1) * 16)
         return;

      // Copying the whole buffer (a few KB) rather than a byte range: a full-resource copy is the path already
      // proven on this game's dgVoodoo-created constant buffers, and the size is irrelevant at this rate.
      if (gd->bloom_cb_bytes != bd.ByteWidth)
      {
         D3D11_BUFFER_DESC sd = {};
         sd.ByteWidth = bd.ByteWidth;
         sd.Usage = D3D11_USAGE_STAGING;
         sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
         for (auto& s : gd->bloom_cb_staging)
         {
            s.reset();
            if (FAILED(native_device->CreateBuffer(&sd, nullptr, s.put())))
            {
               for (auto& r : gd->bloom_cb_staging) // drop a partial allocation rather than run on half a ring
               {
                  r.reset();
               }
               gd->bloom_cb_bytes = 0;
               return;
            }
         }
         gd->bloom_cb_bytes = bd.ByteWidth;
         gd->bloom_cb_writes = 0;
      }

      constexpr uint32_t kSlots = MedalOfHonorAirborneGameDeviceData::kBloomCBSlots;
      native_device_context->CopyResource(gd->bloom_cb_staging[gd->bloom_cb_writes % kSlots].get(), cb.get());
      gd->bloom_cb_writes++;
      if (gd->bloom_cb_writes < kSlots)
         return; // nothing old enough to read yet

      // The slot about to be overwritten next is the oldest one, i.e. the copy issued kSlots - 1 frames ago.
      ID3D11Buffer* oldest = gd->bloom_cb_staging[gd->bloom_cb_writes % kSlots].get();
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(native_device_context->Map(oldest, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) || mapped.pData == nullptr)
         return; // still in flight; try again next frame rather than blocking
      float bloom_scale;
      std::memcpy(&bloom_scale, (const uint8_t*)mapped.pData + kBloomScaleRow * 16, sizeof(bloom_scale));
      native_device_context->Unmap(oldest, 0);
      // Reject implausible readback data rather than let it reach the frame.
      if (bloom_scale >= 0.f && bloom_scale < 100.f)
      {
         gd->bloom_scale_live = bloom_scale;
      }
   }

   // RTV 0 as bound right now, and the resource behind it (both null when nothing is bound). Identifies the canvas at
   // the final color pass, and tests whether a later draw targets that same canvas (Hide UI, so not DEVELOPMENT-only).
   static void GetBoundRenderTarget(ID3D11DeviceContext* native_device_context, ComPtr<ID3D11RenderTargetView>* rtv, ComPtr<ID3D11Resource>* res)
   {
      rtv->reset();
      res->reset();
      native_device_context->OMGetRenderTargets(1, rtv->put(), nullptr);
      if (*rtv)
      {
         (*rtv)->GetResource(res->put());
      }
   }

   // ---- DLAA / FSR 3 Native AA / Luma TAA (vc4 layout in "MotionVectorPatches", the state machine in Core's "SceneMotionVectors") ----
   // The frame camera's view projection in its vc4 copy (row vectors): each shader reads it at its own row, Core keeps it at this one
   static constexpr size_t VIEW_PROJECTION_OFFSET = MotionVectorPatches::frame_camera.row * 16;

   // An upscaler is picked and hasn't failed (it then gives way to SMAA until picked again). Fixed for the whole frame (see
   // "OnPresent"): a selection made after the motion vector state was set would otherwise run the upscaler on mixed state.
   static bool IsSRActive(const DeviceData& device_data)
   {
      return GetGameDeviceData(device_data).sr_active;
   }

   // The game's motion vector state for Core's buffer and bind events, null before the device data exists
   static SceneMotionVectors::State* GetSceneMotionVectors(reshade::api::device* device)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      return ((device_data && device_data->game) ? &GetGameDeviceData(*device_data).mv : nullptr);
   }

   // What "SceneMotionVectors" asks of the game
   struct MotionVectorGame
   {
      static constexpr const char* log_tag = "MOHA";
      static constexpr MotionVectorPatch::Layout layout = MotionVectorPatches::layout;
      static constexpr auto cameras = MotionVectorPatches::cameras;
      static constexpr auto tie_break_rows = MotionVectorPatches::tie_break_rows;
      static constexpr auto frame_camera = MotionVectorPatches::frame_camera;
      static constexpr const char* patch_names[size_t(SceneMotionVectors::PixelShaderPatch::COUNT)] = {"MV PS", "MV PS (mask)", "MV PS (mask)", "", "", "", "", ""};

      // The fp16 scene, single sample, with a shader resource view (the fill and the upscaler read it). Filtered by the resource, not
      // the view (dgVoodoo binds single-slice array views).
      static bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& rtv_desc, const D3D11_TEXTURE2D_DESC& color_desc)
      {
         return rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && color_desc.ArraySize == 1 && color_desc.SampleDesc.Count == 1 && (color_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
      }

      // The frame camera's view projection projects (clip w depends on the position; row vectors: w is each row's 4th value), unlike
      // a screen space draw's ortho transform (the font's), which "FindShaderMatrices" takes for a camera too
      static bool AcceptFrameCamera(const std::vector<uint8_t>& constants)
      {
         if (constants.size() < VIEW_PROJECTION_OFFSET + SceneMotionVectors::CAMERA_SIZE)
            return false;
         const Math::Matrix44D view_projection = SceneMotionVectors::ReadMatrix(constants, VIEW_PROJECTION_OFFSET);
         const double* const m = view_projection.GetData();
         return m[3] != 0.0 || m[7] != 0.0 || m[11] != 0.0 || m[15] != 1.0;
      }

      // The upscalers that read the reactive mask the alpha blended draws write: FSR and Luma TAA (DLSS's current presets ignore it,
      // DLSS-Best-Practices TRN-2)
      static bool ReactiveMaskUsed(const DeviceData& device_data)
      {
         return g_sr_reactive_enable && IsSRActive(device_data) && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
      }

      static bool CanFill(DeviceData& device_data)
      {
         return HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("MOHA Motion Vector Fill CS"));
      }

      // Every alpha blended draw (translucents, decals, additive lights) keeps the motion vectors of what's behind it
      static bool IsExcludedPixelShader(uint32_t /*pixel_shader_hash*/)
      {
         return true;
      }

      static bool FindShaderMatrices(const uint8_t* code, size_t code_size, SceneMotionVectors::Camera* camera, SceneMotionVectors::TieBreakRow* tie_break)
      {
         return MotionVectorPatches::FindShaderMatrices(code, code_size, camera, tie_break);
      }

      // A game pixel shader's "patch", from the bytecode its shader object was created with; empty with "error" if it can't be patched.
      // Every dumped scene pixel shader writes o0 only; others (depth writers) are refused.
      static std::vector<uint8_t> PatchPixelShader(SceneMotionVectors::PixelShaderPatch patch, const uint8_t* code, size_t code_size, std::string* error)
      {
         switch (patch)
         {
         case SceneMotionVectors::PixelShaderPatch::MOTION_VECTORS:
            return MotionVectorPatch::PatchPixelShader(code, code_size, MotionVectorPatches::layout, error, /* targets_only */ true);
         case SceneMotionVectors::PixelShaderPatch::MASK_ALPHA:
         case SceneMotionVectors::PixelShaderPatch::MASK_ADDITIVE:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, MotionVectorPatches::layout, MotionVectorPatches::reactive_slot,
               (patch == SceneMotionVectors::PixelShaderPatch::MASK_ADDITIVE ? MotionVectorPatch::ReactiveMode::ADDITIVE : MotionVectorPatch::ReactiveMode::ALPHA), error);
         default:
            *error = "unused patch";
            return {};
         }
      }
   };

   // Opens the scene at the frame's first mesh draw into output sized depth: takes the scene depth, rolls the last frame's camera and
   // objects over and picks the jitter the whole scene draws with. Once per present (the HUD and later passes never reopen it).
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash, ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint2 depth_size = GetViewTextureSize(dsv);
      if (depth_size.x != uint32_t(device_data.output_resolution.x) || depth_size.y != uint32_t(device_data.output_resolution.y) ||
          !SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash).shader)
         return;
      // Halton (2, 3) over the upscaler's phase count. None until the upscaler is ready (the bridge's helper starting shows the scene as
      // it is, antialiased with SMAA).
      const SR::InstanceData* sr_instance_data = (IsSRActive(device_data) ? device_data.GetSRInstanceData() : nullptr);
      if (sr_instance_data && !sr_implementations[device_data.sr_type]->IsReady(sr_instance_data))
      {
         sr_instance_data = nullptr;
      }
      std::array<float, 2> jitter = ((sr_instance_data || g_mv_force_jitter) ? GetSRJitter(device_data, sr_instance_data) : std::array<float, 2>{});
      // SMAA T2x: its two phase jitter instead (see "SMAAT2xFrames::JitterShift")
      gd.t2x_phase = gd.t2x_frames.Phase(gd.t2x_active, cb_luma_global_settings.FrameIndex);
      if (gd.t2x_phase >= 0)
      {
         const float shift = SMAAT2xFrames::JitterShift(gd.t2x_phase);
         jitter = {shift, shift};
      }
      if (!SceneMotionVectors::BeginFrame(&gd.mv, native_device, native_device_context, dsv, depth_size, jitter))
      {
         gd.t2x_phase = -1;
      }
   }

   // "*texture" made again from "desc" (with "bind_flags", default usage, no CPU access or misc flags) when it's missing or its size or
   // format differ (empty; the caller makes its views again): true if it was (null if that failed). "sharable": for the SR bridge's helper.
   static bool RecreateTexture(ID3D11Device* native_device, D3D11_TEXTURE2D_DESC desc, UINT bind_flags, bool sharable, com_ptr<ID3D11Texture2D>* texture)
   {
      desc.BindFlags = bind_flags;
      desc.MiscFlags = 0;
      desc.CPUAccessFlags = 0;
      desc.Usage = D3D11_USAGE_DEFAULT;
      if (*texture)
      {
         D3D11_TEXTURE2D_DESC current = {};
         (*texture)->GetDesc(&current);
         if (current.Width == desc.Width && current.Height == desc.Height && current.Format == desc.Format)
            return false;
      }
      texture->reset();
      if (sharable)
      {
         SRBridge::CreateSharableTexture(native_device, desc, &*texture);
      }
      else
      {
         native_device->CreateTexture2D(&desc, nullptr, &*texture);
      }
      return true;
   }

   // Whether the scene's end writes into the copy of the scene the first post pass reads ("mv_scene_copy") rather than the scene: the
   // pass reads the copy only, and it's render target bindable (its view made here, "mv_scene_copy_rtv")
   static bool IsSceneCopyTarget(ID3D11Device* native_device, MedalOfHonorAirborneGameDeviceData* gd)
   {
      if (!gd->mv_scene_copy || gd->mv_scene_read_by_end || !gd->mv.scene_rtv)
         return false;
      com_ptr<ID3D11Resource> copy_rtv_resource;
      if (gd->mv_scene_copy_rtv)
      {
         gd->mv_scene_copy_rtv->GetResource(&copy_rtv_resource);
      }
      if (copy_rtv_resource != gd->mv_scene_copy)
      {
         gd->mv_scene_copy_rtv.reset();
         com_ptr<ID3D11Texture2D> copy;
         if (SUCCEEDED(gd->mv_scene_copy->QueryInterface(&copy)))
         {
            D3D11_TEXTURE2D_DESC copy_desc = {};
            copy->GetDesc(&copy_desc);
            D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
            gd->mv.scene_rtv->GetDesc(&rtv_desc);
            if (copy_desc.BindFlags & D3D11_BIND_RENDER_TARGET)
            {
               native_device->CreateRenderTargetView(copy.get(), &rtv_desc, &gd->mv_scene_copy_rtv);
            }
         }
      }
      return gd->mv_scene_copy_rtv != nullptr;
   }

   // "copy" = a GPU copy of "buffer" (default usage, same size and bindings, made again when they change); null without a buffer
   static void CopyToDefaultBuffer(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ID3D11Buffer* buffer, com_ptr<ID3D11Buffer>* copy)
   {
      if (!buffer)
      {
         copy->reset();
         return;
      }
      D3D11_BUFFER_DESC desc;
      buffer->GetDesc(&desc);
      D3D11_BUFFER_DESC copy_desc = {};
      if (*copy)
      {
         (*copy)->GetDesc(&copy_desc);
      }
      if (copy_desc.ByteWidth != desc.ByteWidth || copy_desc.BindFlags != desc.BindFlags)
      {
         copy->reset();
         desc.Usage = D3D11_USAGE_DEFAULT;
         desc.CPUAccessFlags = 0;
         desc.MiscFlags = 0;
         desc.StructureByteStride = 0;
         if (FAILED(native_device->CreateBuffer(&desc, nullptr, &*copy)))
            return;
      }
      native_device_context->CopyResource(copy->get(), buffer);
   }

   // Holds the game's motion blur draw back while the upscaler runs (see "DeferredMotionBlur"): its bound state and copies of its
   // buffers. False if it can't (it then draws now).
   static bool DeferMotionBlur(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, MedalOfHonorAirborneGameDeviceData& gd)
   {
      auto& mb = gd.mv_motion_blur;
      com_ptr<ID3D11ShaderResourceView> source;
      native_device_context->PSGetShaderResources(0, 1, &source);
      if (!source || !gd.mv.accepted_dsv)
         return false;
      source->GetDesc(&mb.source_view_desc);
      // The game's own shaders, not the last motion vector draw's left bound
      PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_vertex_shader);
      PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_pixel_shader);
      mb.vertex_shader.reset();
      native_device_context->VSGetShader(&mb.vertex_shader, nullptr, nullptr);
      mb.pixel_shader.reset();
      native_device_context->PSGetShader(&mb.pixel_shader, nullptr, nullptr);
      mb.input_layout.reset();
      native_device_context->IAGetInputLayout(&mb.input_layout);
      native_device_context->IAGetPrimitiveTopology(&mb.topology);
      com_ptr<ID3D11Buffer> vertex_buffer, index_buffer;
      native_device_context->IAGetVertexBuffers(0, 1, &vertex_buffer, &mb.vertex_stride, &mb.vertex_offset);
      native_device_context->IAGetIndexBuffer(&index_buffer, &mb.index_format, &mb.index_offset);
      CopyToDefaultBuffer(native_device, native_device_context, vertex_buffer.get(), std::addressof(mb.vertex_buffer));
      CopyToDefaultBuffer(native_device, native_device_context, index_buffer.get(), std::addressof(mb.index_buffer));
      com_ptr<ID3D11Buffer> vertex_constants[mb.constant_slots], pixel_constants[mb.constant_slots];
      native_device_context->VSGetConstantBuffers(0, mb.constant_slots, &vertex_constants[0]);
      native_device_context->PSGetConstantBuffers(0, mb.constant_slots, &pixel_constants[0]);
      for (UINT slot = 0; slot < mb.constant_slots; slot++)
      {
         CopyToDefaultBuffer(native_device, native_device_context, vertex_constants[slot].get(), std::addressof(mb.vertex_constants[slot]));
         CopyToDefaultBuffer(native_device, native_device_context, pixel_constants[slot].get(), std::addressof(mb.pixel_constants[slot]));
      }
      mb.sampler.reset();
      native_device_context->PSGetSamplers(0, 1, &mb.sampler);
      mb.blend_state.reset();
      native_device_context->OMGetBlendState(&mb.blend_state, mb.blend_factor, &mb.sample_mask);
      mb.rasterizer_state.reset();
      native_device_context->RSGetState(&mb.rasterizer_state);
      UINT viewports = 1;
      native_device_context->RSGetViewports(&viewports, &mb.viewport);
      mb.draw = last_draw_dispatch_data;
      if (!mb.vertex_shader || !mb.pixel_shader || !mb.vertex_buffer || (mb.draw.indexed && !mb.index_buffer) || mb.draw.indirect)
         return false;
      mb.scene_dsv.reset(gd.mv.accepted_dsv);
      mb.pending = true;
      mb.depth_cleared = false;
      return true;
   }

   // The held back motion blur, drawn on the upscaled scene into what the first post pass reads. After the first person weapon's
   // depth clear, the depth test against the scene depth (all at 1 but the weapon's) keeps it to the world's pixels, as it was drawn
   // before the weapon. Inside "EndScene"'s state cache (the vertex and index buffers it doesn't cache are put back here).
   static bool ReplayMotionBlur(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, MedalOfHonorAirborneGameDeviceData& gd)
   {
      auto& mb = gd.mv_motion_blur;
      if (!std::exchange(mb.pending, false) || !gd.mv.scene_color || !gd.mv.scene_rtv)
         return false;
      const bool into_copy = IsSceneCopyTarget(native_device, &gd);
      ID3D11Resource* const target = (into_copy ? gd.mv_scene_copy.get() : gd.mv.scene_color.get());
      ID3D11RenderTargetView* const target_rtv = (into_copy ? gd.mv_scene_copy_rtv.get() : gd.mv.scene_rtv.get());
      com_ptr<ID3D11Texture2D> target_texture;
      if (FAILED(target->QueryInterface(&target_texture)))
         return false;
      D3D11_TEXTURE2D_DESC source_desc = {};
      target_texture->GetDesc(&source_desc);
      if (RecreateTexture(native_device, source_desc, D3D11_BIND_SHADER_RESOURCE, /* sharable */ false, std::addressof(mb.source)))
      {
         mb.source_srv.reset();
         if (mb.source)
         {
            native_device->CreateShaderResourceView(mb.source.get(), &mb.source_view_desc, &mb.source_srv);
         }
      }
      if (!mb.depth_stencil_state)
      {
         D3D11_DEPTH_STENCIL_DESC depth_desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
         depth_desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
         depth_desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
         native_device->CreateDepthStencilState(&depth_desc, &mb.depth_stencil_state);
      }
      if (!mb.source_srv || !mb.depth_stencil_state)
         return false;
      native_device_context->CopyResource(mb.source.get(), target);
      // The weapon's mask: the depth copied, of its resource's typeless format (D24S8 or D32, with or without stencil)
      ID3D11ShaderResourceView* weapon_mask = nullptr;
      if (mb.depth_cleared)
      {
         com_ptr<ID3D11Texture2D> depth_texture;
         D3D11_TEXTURE2D_DESC depth_desc = {};
         if (gd.mv.depth && SUCCEEDED(gd.mv.depth->QueryInterface(&depth_texture)))
         {
            depth_texture->GetDesc(&depth_desc);
         }
         DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
         switch (depth_desc.Format)
         {
         case DXGI_FORMAT_R24G8_TYPELESS:
            view_format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            break;
         case DXGI_FORMAT_R32G8X24_TYPELESS:
            view_format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
            break;
         case DXGI_FORMAT_R32_TYPELESS:
            view_format = DXGI_FORMAT_R32_FLOAT;
            break;
         default:
            break;
         }
         if (depth_texture && depth_desc.SampleDesc.Count == 1 && view_format != DXGI_FORMAT_UNKNOWN)
         {
            if (RecreateTexture(native_device, depth_desc, D3D11_BIND_SHADER_RESOURCE, /* sharable */ false, std::addressof(mb.weapon_depth)))
            {
               mb.weapon_depth_srv.reset();
               const CD3D11_SHADER_RESOURCE_VIEW_DESC view_desc(D3D11_SRV_DIMENSION_TEXTURE2D, view_format, 0, 1);
               if (mb.weapon_depth)
               {
                  native_device->CreateShaderResourceView(mb.weapon_depth.get(), &view_desc, &mb.weapon_depth_srv);
               }
            }
         }
         else
         {
            mb.weapon_depth.reset();
            mb.weapon_depth_srv.reset();
         }
         if (mb.weapon_depth_srv)
         {
            native_device_context->CopyResource(mb.weapon_depth.get(), gd.mv.depth.get());
            weapon_mask = mb.weapon_depth_srv.get();
         }
      }

      com_ptr<ID3D11Buffer> vertex_buffer, index_buffer;
      UINT vertex_stride = 0, vertex_offset = 0, index_offset = 0;
      DXGI_FORMAT index_format = DXGI_FORMAT_UNKNOWN;
      native_device_context->IAGetVertexBuffers(0, 1, &vertex_buffer, &vertex_stride, &vertex_offset);
      native_device_context->IAGetIndexBuffer(&index_buffer, &index_format, &index_offset);

      // Every pixel at depth 1: the test passes where the scene depth is still the clear's
      D3D11_VIEWPORT viewport = mb.viewport;
      viewport.MinDepth = 1.f;
      viewport.MaxDepth = 1.f;
      native_device_context->OMSetRenderTargets(1, &target_rtv, mb.depth_cleared ? mb.scene_dsv.get() : nullptr);
      native_device_context->OMSetDepthStencilState(mb.depth_stencil_state.get(), 0);
      native_device_context->OMSetBlendState(mb.blend_state.get(), mb.blend_factor, mb.sample_mask);
      native_device_context->RSSetState(mb.rasterizer_state.get());
      native_device_context->RSSetViewports(1, &viewport);
      native_device_context->IASetInputLayout(mb.input_layout.get());
      native_device_context->IASetPrimitiveTopology(mb.topology);
      ID3D11Buffer* const replay_vertex_buffer = mb.vertex_buffer.get();
      native_device_context->IASetVertexBuffers(0, 1, &replay_vertex_buffer, &mb.vertex_stride, &mb.vertex_offset);
      native_device_context->IASetIndexBuffer(mb.index_buffer.get(), mb.index_format, mb.index_offset);
      ID3D11Buffer* vertex_constants[mb.constant_slots];
      ID3D11Buffer* pixel_constants[mb.constant_slots];
      for (UINT slot = 0; slot < mb.constant_slots; slot++)
      {
         vertex_constants[slot] = mb.vertex_constants[slot].get();
         pixel_constants[slot] = mb.pixel_constants[slot].get();
      }
      native_device_context->VSSetConstantBuffers(0, mb.constant_slots, vertex_constants);
      native_device_context->PSSetConstantBuffers(0, mb.constant_slots, pixel_constants);
      ID3D11ShaderResourceView* const srvs[2] = {mb.source_srv.get(), weapon_mask};
      native_device_context->PSSetShaderResources(0, UINT(std::size(srvs)), srvs);
      ID3D11SamplerState* const sampler = mb.sampler.get();
      native_device_context->PSSetSamplers(0, 1, &sampler);
      native_device_context->VSSetShader(mb.vertex_shader.get(), nullptr, 0);
      native_device_context->PSSetShader(mb.pixel_shader.get(), nullptr, 0);
      if (mb.draw.indexed)
      {
         native_device_context->DrawIndexed(mb.draw.index_count, mb.draw.first_index, mb.draw.vertex_offset);
      }
      else
      {
         native_device_context->Draw(mb.draw.vertex_count, mb.draw.first_vertex);
      }

      ID3D11Buffer* const restored_vertex_buffer = vertex_buffer.get();
      native_device_context->IASetVertexBuffers(0, 1, &restored_vertex_buffer, &vertex_stride, &vertex_offset);
      native_device_context->IASetIndexBuffer(index_buffer.get(), index_format, index_offset);
#if DEVELOPMENT
      gd.motion_blur_replays++;
      gd.motion_blur_masked += mb.depth_cleared;
#endif
      return true;
   }

   // The first person weapon's depth clear after the held back motion blur (see "ReplayMotionBlur")
   static bool OnClearDepthStencilView(reshade::api::command_list* cmd_list, reshade::api::resource_view dsv, const float* depth, const uint8_t* stencil, uint32_t rect_count, const reshade::api::rect* rects)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (!depth || !device_data || !device_data->game)
         return false;
      auto& gd = GetGameDeviceData(*device_data);
      if (!gd.mv_motion_blur.pending || *depth != 1.f || rect_count != 0)
         return false;
      com_ptr<ID3D11Resource> cleared;
      reinterpret_cast<ID3D11DepthStencilView*>(dsv.handle)->GetResource(&cleared);
      if (cleared == gd.mv.depth)
      {
         gd.mv_motion_blur.depth_cleared = true;
      }
      return false;
   }

   // The upscaler (DLAA, FSR 3 Native AA, XeSS or Luma TAA) on the jittered scene, its depth (from its alpha, see the fill) and the motion vectors; the result goes
   // back into the scene's color (or its copy, see "mv_scene_copy"), its alpha (the post passes' linear depth) kept. False if it
   // didn't draw (missing input, or the upscaler failed).
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool reactive_mask)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
      if (!gd.mv.texture || !gd.mv.camera || !gd.mv.device_depth || !gd.mv.scene_color || !gd.mv.scene_rtv || !copy_vs || !copy_ps)
         return false;
      com_ptr<ID3D11Texture2D> scene;
      if (FAILED(gd.mv.scene_color->QueryInterface(&scene)))
         return false;
      D3D11_TEXTURE2D_DESC scene_desc;
      scene->GetDesc(&scene_desc);
      SR::InstanceData* const sr_instance_data = device_data.GetSRInstanceData();
      if (!sr_instance_data)
         return false;

      const CD3D11_TEXTURE2D_DESC output_desc(DXGI_FORMAT_R16G16B16A16_FLOAT, scene_desc.Width, scene_desc.Height, 1, 1);
      if (RecreateTexture(native_device, output_desc, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, /* sharable */ true, std::addressof(device_data.sr_output_color)))
      {
         gd.sr_output_srv.reset();
         if (device_data.sr_output_color)
         {
            native_device->CreateShaderResourceView(device_data.sr_output_color.get(), nullptr, &gd.sr_output_srv);
         }
      }
      if (!device_data.sr_output_color || !gd.sr_output_srv)
      {
         // Back to SMAA until the upscaler is picked again
         device_data.sr_suppressed = true;
         return false;
      }
      if (!gd.sr_rgb_blend_state)
      {
         D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
         blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
         native_device->CreateBlendState(&blend_desc, &gd.sr_rgb_blend_state);
         if (!gd.sr_rgb_blend_state)
            return false;
      }

      // FSR needs the camera (vc4's view projection multiplies row vectors)
      const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(reinterpret_cast<const float*>(gd.mv.camera->data() + VIEW_PROJECTION_OFFSET), /* row_vectors */ true);

      const SR::SettingsData settings_data = {
         .output_width = scene_desc.Width,
         .output_height = scene_desc.Height,
         .render_width = scene_desc.Width,
         .render_height = scene_desc.Height,
         .hdr = true,
         // The motion vectors are UV deltas, previous minus current
         .mvs_x_scale = float(scene_desc.Width),
         .mvs_y_scale = float(scene_desc.Height),
         // DLSS's own (DLSS-Best-Practices EXP-4 canon; presets L and M ignore the texture anyway); FSR's clips highlights
         // (FSR-Best-Practices FIN-3), and the scene is already exposed
         .auto_exposure = (device_data.sr_type != SR::Type::FSR),
         .render_preset = dlss_render_preset,
      };
      sr_implementations[device_data.sr_type]->UpdateSettings(sr_instance_data, native_device_context, settings_data);

      // FSR requires a FOV (it errors on 0), and both take near and far: a camera without an up axis or a usable projection keeps the
      // last ones
      if (camera.vert_fov > 0.0)
      {
         gd.sr_vert_fov = float(camera.vert_fov);
      }
      if (camera.near_plane > 0.0)
      {
         gd.sr_near_plane = float(camera.near_plane);
         gd.sr_far_plane = float(camera.far_plane);
      }
      SR::SuperResolutionImpl::DrawData draw_data = {
         .reset = device_data.force_reset_sr,
         .output_color = device_data.sr_output_color.get(),
         .source_color = scene.get(),
         .motion_vectors = gd.mv.texture.get(),
         .depth_buffer = gd.mv.device_depth.get(),
         // The reactive masks (FSR and Luma TAA; DLSS ignores them)
         .bias_mask = (reactive_mask ? gd.mv.reactive.get() : nullptr),
         .transparency_alpha = (reactive_mask ? gd.mv.transparency.get() : nullptr),
         // As applied (pixels, +y down)
         .jitter_x = gd.mv.jitter[0],
         .jitter_y = gd.mv.jitter[1],
         .vert_fov = gd.sr_vert_fov,
         .near_plane = gd.sr_near_plane,
         .far_plane = gd.sr_far_plane,
      };
      if (!sr_implementations[device_data.sr_type]->Draw(sr_instance_data, native_device_context, draw_data))
      {
         // Back to SMAA until the upscaler is picked again
         device_data.sr_suppressed = true;
         return false;
      }
      // The copy's alpha is the game's resolve of the same scene (the RGB write mask keeps its linear depth)
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.sr_rgb_blend_state.get(), nullptr, copy_vs, copy_ps,
         gd.sr_output_srv.get(), (IsSceneCopyTarget(native_device, &gd) ? gd.mv_scene_copy_rtv.get() : gd.mv.scene_rtv.get()), scene_desc.Width, scene_desc.Height);
      // Not while the bridge's helper starts (the color copied as it is): SMAA stays on and the next frame resets
      device_data.has_drawn_sr = sr_implementations[device_data.sr_type]->IsReady(sr_instance_data);
      return true;
   }

   // Under an upscaler or SMAA T2x, at the gather's draw: its DoF amount for every scene pixel, blended into last frame's (see "Luma_MOHA_DOFHistory.hlsl"),
   // from what it reads (t0, b3/b4). The new history's view, null if it didn't draw (the gather then keeps its own amount).
   static ID3D11ShaderResourceView* DrawDOFHistory(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const history_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("MOHA DOF History CS"));
      // SMAA T2x's jitter flips it the same way, and its frames have the motion vectors too
      if (!g_dof_history_enable || !(device_data.has_drawn_sr || (gd.t2x_phase >= 0 && gd.mv_filled)) || !history_shader || !gd.mv.srv)
         return nullptr;
      const uint2 size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
      const bool resized = size.x != gd.dof_history_size.x || size.y != gd.dof_history_size.y;
      if (resized)
      {
         gd.ReleaseDOFHistory();
         gd.dof_history_size = size;
         const CD3D11_TEXTURE2D_DESC history_desc(DXGI_FORMAT_R16_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         for (size_t i = 0; i < std::size(gd.dof_history_srvs); i++)
         {
            com_ptr<ID3D11Texture2D> texture;
            if (SUCCEEDED(native_device->CreateTexture2D(&history_desc, nullptr, &texture)))
            {
               native_device->CreateShaderResourceView(texture.get(), nullptr, &gd.dof_history_srvs[i]);
               native_device->CreateUnorderedAccessView(texture.get(), nullptr, &gd.dof_history_uavs[i]);
            }
         }
      }
      const uint32_t previous = gd.dof_history_index, next = gd.dof_history_index ^ 1;
      // Weight of this frame: 0.1 (about ten frames, BL GOTY's), 1 when the history restarts with the upscaler's
      const CB::DOFHistoryConstants constants = {.history_weight = ((!resized && gd.dof_history_valid && !device_data.force_reset_sr) ? 0.1f : 1.f)};
      com_ptr<ID3D11ShaderResourceView> scene_srv;
      native_device_context->PSGetShaderResources(0, 1, &scene_srv);
      if (!scene_srv || !gd.dof_history_srvs[previous] || !gd.dof_history_uavs[next] ||
          !PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.dof_history_buffer), &constants, sizeof(constants)))
         return nullptr;

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // dgVoodoo's b3 (the texture masks) and b4 (the gather's DoF rows)
      com_ptr<ID3D11Buffer> game_constants[2];
      native_device_context->PSGetConstantBuffers(3, UINT(std::size(game_constants)), &game_constants[0]);
      ID3D11Buffer* const buffers[5] = {gd.dof_history_buffer.get(), nullptr, nullptr, game_constants[0].get(), game_constants[1].get()};
      ID3D11ShaderResourceView* const srvs[3] = {scene_srv.get(), gd.mv.srv.get(), gd.dof_history_srvs[previous].get()};
      ID3D11UnorderedAccessView* const uav = gd.dof_history_uavs[next].get();
      ID3D11SamplerState* const linear_sampler = device_data.sampler_state_linear.get();
      native_device_context->CSSetConstantBuffers(0, UINT(std::size(buffers)), buffers);
      native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
      native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
      native_device_context->CSSetSamplers(0, 1, &linear_sampler);
      native_device_context->CSSetShader(history_shader, nullptr, 0);
      native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
      compute_state.Restore(native_device_context);
      gd.dof_history_index = next;
      gd.dof_history_drawn = true;
      return gd.dof_history_srvs[next].get();
   }

   // The depth and camera motion fill (see "Luma_MOHA_MotionVectorFill.hlsl"), with the reactive masks if "write_reactive". The caller
   // caches and restores the state. False if it didn't run.
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_reactive)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("MOHA Motion Vector Fill CS"));
      if (gd.mv_scene_srv)
      {
         com_ptr<ID3D11Resource> srv_resource;
         gd.mv_scene_srv->GetResource(&srv_resource);
         if (srv_resource != gd.mv.scene_color)
         {
            gd.mv_scene_srv.reset();
         }
      }
      if (!fill_shader || !gd.mv.camera || !gd.mv.scene_color ||
          (!gd.mv_scene_srv && FAILED(native_device->CreateShaderResourceView(gd.mv.scene_color.get(), nullptr, &gd.mv_scene_srv))))
         return false;
      const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(reinterpret_cast<const float*>(gd.mv.camera->data() + VIEW_PROJECTION_OFFSET), /* row_vectors */ true);
      const CB::MotionVectorFillConstants constants = {
         .reprojection = gd.mv.reprojection,
         .jitter_ndc = {gd.mv.jitter_ndc[0], gd.mv.jitter_ndc[1]},
         .depth_from_view = {float(camera.depth_a), float(camera.depth_b)},
         .reactive_scale = g_sr_reactive_scale,
         .reactive_threshold = g_sr_reactive_threshold,
         .reactive_enabled = (write_reactive ? 1.f : 0.f),
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.mv.fill_buffer), &constants, sizeof(constants)))
         return false;
      // The scene and the motion vectors may be bound as render targets
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      ID3D11Buffer* const buffer = gd.mv.fill_buffer.get();
      ID3D11ShaderResourceView* const srvs[2] = {gd.mv_scene_srv.get(), (write_reactive ? gd.mv.reactive_target_srv.get() : nullptr)};
      ID3D11UnorderedAccessView* const uavs[4] = {gd.mv.uav.get(), gd.mv.device_depth_uav.get(), (write_reactive ? gd.mv.reactive_uav.get() : nullptr), (write_reactive ? gd.mv.transparency_uav.get() : nullptr)};
      native_device_context->CSSetConstantBuffers(0, 1, &buffer);
      native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
      native_device_context->CSSetShader(fill_shader, nullptr, 0);
      native_device_context->Dispatch((uint32_t(device_data.output_resolution.x) + 7) / 8, (uint32_t(device_data.output_resolution.y) + 7) / 8, 1);
      ID3D11UnorderedAccessView* const null_uavs[std::size(uavs)] = {};
      ID3D11ShaderResourceView* const null_srvs[std::size(srvs)] = {};
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(null_uavs)), null_uavs, nullptr);
      native_device_context->CSSetShaderResources(0, UINT(std::size(null_srvs)), null_srvs);
      gd.mv_filled = true;
      if (write_reactive)
      {
         gd.mv.sr_reactive_frame = cb_luma_global_settings.FrameIndex;
      }
      return true;
   }

   // Ends the scene at its first post pass: the fill (the camera motion, the depth, the reactive masks), the upscaler and the held back
   // motion blur, all before that pass reads the scene
   static void EndScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.mv.scene_open = false;
      gd.mv.scene_done = true;
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The reactive and transparency & composition masks, written by the fill from what the alpha blended draws wrote
      const bool reactive = MotionVectorGame::ReactiveMaskUsed(device_data) && gd.mv.reactive_target_srv;
      const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
      const bool write_reactive = reactive && SceneMotionVectors::EnsureReactiveMasks(&gd.mv, native_device, native_device_context, output_size, /*previous*/ false);
      const bool filled = std::exchange(gd.mv.fill_pending, false) && FillMotionVectors(native_device, native_device_context, device_data, write_reactive);
      // The upscaler's depth comes from the fill
      const bool upscaled = IsSRActive(device_data) && filled && DrawUpscaler(native_device, native_device_context, device_data, write_reactive);
#if DEVELOPMENT
      gd.mv.stats.sr_draws += upscaled;
#endif
      const bool blurred = ReplayMotionBlur(native_device, native_device_context, gd);
      // Both drew into the copy the first post pass reads, or into the scene, which the copy then takes again
      if ((upscaled || blurred) && gd.mv_scene_copy && !IsSceneCopyTarget(native_device, &gd))
      {
         native_device_context->CopyResource(gd.mv_scene_copy.get(), gd.mv.scene_color.get());
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

public:
   // The motion vector events (Core's: the motion vector target in every blend state, the tracked bindings and the vc4 copies) and the
   // first person weapon's depth clear (see "ReplayMotionBlur")
   static void SetEvents(bool enable)
   {
      SceneMotionVectors::SetEvents<GetSceneMotionVectors>(enable);
      if (enable)
      {
         reshade::register_event<reshade::addon_event::clear_depth_stencil_view>(OnClearDepthStencilView);
      }
      else
      {
         reshade::unregister_event<reshade::addon_event::clear_depth_stencil_view>(OnClearDepthStencilView);
      }
   }

   void OnInit(bool async) override
   {
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"hide_ui", &g_hide_ui}, {"mv_enable", &g_mv_enable}, {"mv_debug_view", &g_mv_debug_view}, {"mv_force_jitter", &g_mv_force_jitter}, {"sr_reactive_enable", &g_sr_reactive_enable}, {"sr_reactive_debug_view", &g_sr_reactive_debug_view}, { "dof_history_enable",
                               &g_dof_history_enable }});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("mv.velocity", mv.texture), MCP_GAME_TEXTURE("mv.depth", mv.device_depth), MCP_GAME_TEXTURE("sr.reactive", mv.reactive), MCP_GAME_TEXTURE("sr.transparency", mv.transparency)});
      Mcp::RegisterMirroredToggle("luma_bloom_enable", &g_luma_bloom_enable, &cb_luma_global_settings.GameSettings.LumaBloomEnable);
      Mcp::RegisterValues({{"bloom_intensity", &g_bloom_intensity, 0.f, 2.f}});
#if ENABLE_SMAA
      Mcp::RegisterToggles({{"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"smaa_predication", &g_smaa_predication}, { "smaa_pred_debug",
                               &g_smaa_pred_debug }});
      Mcp::RegisterValues({{"smaa_pred_tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f}, {"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.input", tex_input),
         MCP_GAME_TEXTURE("smaa.input_linear", tex_input_linear),
         MCP_GAME_TEXTURE("smaa.pred_mask", tex_pred),
         MCP_GAME_TEXTURE("smaa.output", tex_smaa_out),
         MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames.textures[0]),
         MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames.textures[1])});
#endif
#endif
      // Game-specific toggles consumed by both replaced final passes (Luma_MOHA_Tonemap.hlsl).
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", '1', true, false, "0 - SDR: Vanilla (clamped reference)\n1 - HDR: extended native grade + MacLeod-Boynton hue emulation + C-infinity display map (SDR displays keep the vanilla grade)", 1},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

#if ENABLE_SMAA
      // The 6 SMAA passes are auto-registered by Core from "Luma_SMAA_impl". Ours: the linear decode its blend reads,
      // and the predication CS that turns the scene buffer's alpha (linear depth) into R16F edge-ness in [0,1].
      native_shaders_definitions.emplace(CompileTimeStringHash("MOHA SMAA Linearize CS"),
         ShaderDefinition("Luma_MOHA_SMAALinearize", reshade::api::pipeline_subobject_type::compute_shader));
      native_shaders_definitions.emplace(CompileTimeStringHash("MOHA Depth Extract CS"),
         ShaderDefinition("Luma_MOHA_DepthExtract", reshade::api::pipeline_subobject_type::compute_shader));
      // SMAA T2x's own passes ("SMAA_T2X" in Luma_SMAA_impl.hlsl). The edge detection and the vertex shaders are 1x's.
      native_shaders_definitions.emplace(CompileTimeStringHash("MOHA SMAA T2x Blending Weight Calculation PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = { {"SMAA_T2X", "1"} }});
      native_shaders_definitions.emplace(CompileTimeStringHash("MOHA SMAA T2x Neighborhood Blending PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = { {"SMAA_T2X", "1"} }});
      native_shaders_definitions.emplace(CompileTimeStringHash("MOHA SMAA T2x Resolve PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = { {"SMAA_T2X", "1"} }});
#endif

      sr_game_tooltip = "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n";

      // DLSS/FSR/Luma TAA: their depth and the camera motion from the scene's alpha, the CPU copies of vc4 (dgVoodoo maps it or
      // updates it), and the motion vector target in every blend state (see "SetEvents")
      native_shaders_definitions.emplace(CompileTimeStringHash("MOHA Motion Vector Fill CS"),
         ShaderDefinition("Luma_MOHA_MotionVectorFill", reshade::api::pipeline_subobject_type::compute_shader));
      // Upscalers and SMAA T2x: the gather's DoF amount accumulated per pixel (the jittered depth flips it at silhouettes)
      native_shaders_definitions.emplace(CompileTimeStringHash("MOHA DOF History CS"),
         ShaderDefinition("Luma_MOHA_DOFHistory", reshade::api::pipeline_subobject_type::compute_shader));
      SetEvents(true);

      // Buffers stay in GAMMA space: the gamma-SDR HUD blends onto this canvas and a linear buffer washes it out.
      // Replaced passes pre-scale by Game/UIPaperWhite (UI_DRAW_TYPE 2); Core's composition encodes scRGB.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1'); // game shipped gamma-2.2 SDR
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1'); // gamut-map wild colors in composition
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');       // HUD gets its own UIPaperWhite + gamma blend

      // dgVoodoo binds b0-b5 only (measured on every captured draw), so b9/b10 (the motion vector draws, see
      // "MotionVectorPatches"), b11 (Core's DrawBloom constants) and b12/b13 are free for Luma.
      // luma_data is used by the Display Composition; luma_ui stays off (UI drawn by the game).
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // Manual Scene + UI Paper White sliders instead of the OS HDR reference level. Core gates the separate
      // "UI Paper White" slider on UI_DRAW_TYPE >= 1 && !use_os_reference_white_level.
      use_os_reference_white_level = false;

      // User grade controls (read in Luma_MOHA_Tonemap.hlsl via LumaSettings.GameSettings). All vanilla by default.
      default_luma_global_game_settings.Exposure = 1.f; // multiplier (1x)
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f; // Off: the reference's whitening is skipped, highlights keep their own purity
      default_luma_global_game_settings.BloomIntensity = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Dithering = 1.f; // subtle anti-banding on by default
      default_luma_global_game_settings.LumaBloomEnable = (ENABLE_BLOOM ? 1.f : 0.f);
      // 1.0 is exactly where the game's own bright-pass sits, and the scene peaks at ~3.9: only real sources bloom.
      default_luma_global_game_settings.BloomThreshold = 1.f;
      // Light AutoHDR on the Bink movie pass (Video_0x1AAC12AD): movies bypass the scene passes entirely, so
      // without it they sit flat at paper white. The pair is BL2's calibrated one (peak ~165 nits at 0.5 against an
      // 80-nit white, i.e. ~419 nits at a 203-nit paper white).
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new MedalOfHonorAirborneGameDeviceData;
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      auto& gd = GetGameDeviceData(device_data);
      SceneMotionVectors::RegisterDevValues(gd.mv, &device_data);
      Mcp::RegisterCounters({{"mv.motion_blur_replays", &gd.last_motion_blur_replays}, { "mv.motion_blur_masked",
                                &gd.last_motion_blur_masked }},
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

#if ENABLE_SMAA
   // SMAA on the graded gamma canvas from the post-draw callback, so it lands after the grade and before the HUD. TW2/BL2 chain:
   // snapshot -> linear decode -> DrawSMAA (-> T2x resolve) into the canvas RTV, or into the RCAS intermediate. No-op if incomplete.
   // Without "smaa" (the upscaler antialiased the frame, ME1's shape) only RCAS runs: snapshot -> RCAS -> canvas.
   void RunPostFinalGradeSMAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, MedalOfHonorAirborneGameDeviceData& gd, ID3D11Resource* canvas_res, ID3D11RenderTargetView* canvas_rtv, bool smaa)
   {
      uint4 cinfo{};
      DXGI_FORMAT cfmt = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(canvas_res, cinfo, cfmt);
      const uint32_t w = cinfo.x, h = cinfo.y;
      if (w == 0 || h == 0 || cfmt == DXGI_FORMAT_UNKNOWN)
         return;

      // Resolution change: drop every size-bound resource of ours, so each is recreated at the new size (below; Core's DrawSMAA
      // checks its own). The constant buffers do not depend on the size and stay.
      if (gd.smaa_w != w || gd.smaa_h != h)
      {
         gd.ReleaseSMAAScratch();
         gd.smaa_w = w;
         gd.smaa_h = h;
      }

      // RCAS decides the chain's SHAPE, so resolve it before allocating anything: with sharpening off the last SMAA pass writes the
      // canvas directly, which removes both a full-frame write-back and the intermediate.
      bool do_sharpen = g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data);

      if (!smaa)
      {
         if (!do_sharpen)
            return;
         if (!gd.srv_input)
         {
            gd.tex_input.reset();
            if (CreateDefaultTex(native_device, w, h, D3D11_BIND_SHADER_RESOURCE, gd.tex_input, cfmt))
            {
               native_device->CreateShaderResourceView(gd.tex_input.get(), nullptr, gd.srv_input.put());
            }
         }
         if (!gd.srv_input)
            return;
         native_device_context->CopyResource(gd.tex_input.get(), canvas_res);
         DrawRCAS(native_device_context, device_data, gd.srv_input.get(), canvas_rtv, g_rcas_sharpness);
         return;
      }

      gd.smaa_idle_frames = 0;

      // Shader-readiness gate (async loader / dev live-reload): skip SMAA this frame if anything is missing.
      auto* linearize_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("MOHA SMAA Linearize CS"));
      if (!linearize_cs || !HasSMAAShaders(device_data))
         return;

      // Edge-ness from the scene alpha (linear depth). Scale and mask fall back together: 2.0 with a null mask would
      // raise the threshold frame-wide. The CS maps texels 1:1, hence the size check.
      auto* pred_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("MOHA Depth Extract CS"));
      bool pred_ok = g_smaa_predication && gd.srv_scene.get() != nullptr && pred_cs != nullptr;
      if (pred_ok)
      {
         pred_ok = GetViewTextureSize(gd.srv_scene.get()) == uint2{w, h};
      }
      if (pred_ok)
      {
         // Luma_MOHA_DepthExtract.hlsl's "RelativeTolerance" (b0)
         const float relative_tolerance[4] = {g_smaa_pred_tolerance, 0.f, 0.f, 0.f};
         const bool pred_cb_written = PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_pred), relative_tolerance, sizeof(relative_tolerance));
         if (!gd.uav_pred || !gd.srv_pred)
         {
            gd.ReleasePredicationScratch();
            if (CreateDefaultTex(native_device, w, h, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, gd.tex_pred, DXGI_FORMAT_R16_FLOAT))
            {
               native_device->CreateUnorderedAccessView(gd.tex_pred.get(), nullptr, gd.uav_pred.put());
               native_device->CreateShaderResourceView(gd.tex_pred.get(), nullptr, gd.srv_pred.put());
            }
         }
         pred_ok = pred_cb_written && gd.uav_pred && gd.srv_pred;
      }

      if (do_sharpen)
      {
         if (!gd.tex_smaa_out_rtv || !gd.tex_smaa_out_srv)
         {
            gd.ReleaseSharpenScratch();
            if (CreateDefaultTex(native_device, w, h, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, gd.tex_smaa_out, cfmt))
            {
               native_device->CreateRenderTargetView(gd.tex_smaa_out.get(), nullptr, gd.tex_smaa_out_rtv.put());
               native_device->CreateShaderResourceView(gd.tex_smaa_out.get(), nullptr, gd.tex_smaa_out_srv.put());
            }
         }
         if (!gd.tex_smaa_out_rtv || !gd.tex_smaa_out_srv)
         {
            do_sharpen = false; // allocation failed: fall back to the un-sharpened chain rather than dropping SMAA
         }
      }

      if (!gd.srv_input || !gd.uav_input_linear || !gd.srv_input_linear)
      {
         gd.srv_input.reset();
         gd.tex_input.reset();
         gd.ReleaseLinearInputScratch();
         if (CreateDefaultTex(native_device, w, h, D3D11_BIND_SHADER_RESOURCE, gd.tex_input, cfmt) &&
             CreateDefaultTex(native_device, w, h, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, gd.tex_input_linear, DXGI_FORMAT_R16G16B16A16_FLOAT))
         {
            native_device->CreateShaderResourceView(gd.tex_input.get(), nullptr, gd.srv_input.put());
            native_device->CreateUnorderedAccessView(gd.tex_input_linear.get(), nullptr, gd.uav_input_linear.put());
            native_device->CreateShaderResourceView(gd.tex_input_linear.get(), nullptr, gd.srv_input_linear.put());
         }
      }
      if (!gd.srv_input || !gd.uav_input_linear || !gd.srv_input_linear)
         return;

      native_device_context->CopyResource(gd.tex_input.get(), canvas_res);

      {
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         compute_state.Cache(native_device_context, device_data.uav_max_count);

         // Linear-light decode of the snapshot for the neighborhood blend (Luma_MOHA_SMAALinearize.hlsl).
         ID3D11ShaderResourceView* lin_srv = gd.srv_input.get();
         ID3D11UnorderedAccessView* lin_uav = gd.uav_input_linear.get();
         native_device_context->CSSetUnorderedAccessViews(0, 1, &lin_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &lin_srv);
         native_device_context->CSSetShader(linearize_cs, nullptr, 0);
         native_device_context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);

         // Scene alpha (linear depth) -> plane-deviation edge-ness in R16F; see Luma_MOHA_DepthExtract.hlsl for why
         // this is an edge test rather than a depth rescale.
         if (pred_ok)
         {
            ID3D11ShaderResourceView* pred_srv = gd.srv_scene.get();
            ID3D11UnorderedAccessView* pred_uav = gd.uav_pred.get();
            ID3D11Buffer* pred_cb = gd.cb_pred.get();
            native_device_context->CSSetUnorderedAccessViews(0, 1, &pred_uav, nullptr);
            native_device_context->CSSetShaderResources(0, 1, &pred_srv);
            native_device_context->CSSetConstantBuffers(0, 1, &pred_cb);
            native_device_context->CSSetShader(pred_cs, nullptr, 0);
            native_device_context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
         }

         compute_state.Restore(native_device_context);
      }

      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
#if DEVELOPMENT
      // Calibration aid, driven from the Anti-Aliasing section. Reads the mask that was just written.
      if (pred_ok && g_smaa_pred_debug)
      {
         auto* copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
         if (copy_vs != nullptr && copy_ps != nullptr)
         {
            // The mask is single-channel, so Core's copy lands it in red, unmistakably a debug view. It replaces the antialiased
            // frame rather than blending over it, hence the early return.
            DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr,
               copy_vs, copy_ps, gd.srv_pred.get(), canvas_rtv, w, h, false);
            return;
         }
      }
#endif

      // SMAA T2x: SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the chain's
      // output (Mirror's Edge's). It needs this frame's motion vectors from the fill, at the canvas' size. Without them this frame is
      // 1x and the next one doesn't jitter.
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("MOHA SMAA T2x Blending Weight Calculation PS"));
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("MOHA SMAA T2x Neighborhood Blending PS"));
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("MOHA SMAA T2x Resolve PS"));
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      bool t2x = gd.t2x_active && gd.mv_filled && gd.mv.srv && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps && copy_vs && GetViewTextureSize(gd.mv.srv.get()) == uint2{w, h};
      bool t2x_history = gd.t2x_frames.HasHistory(frame_index);
      if (t2x)
      {
         t2x = gd.t2x_frames.Ensure(native_device, uint2{w, h}, &t2x_history);
      }

      // b1: the metrics, the predication threshold scale and T2x's subsample indices for the jitter phase (see "OpenScene"), 0 for 1x
      const float subsample_indices = SMAAT2xFrames::SubsampleIndices(t2x ? gd.t2x_phase : -1);
      const CB::SmaaMetrics metrics = {
         .rt_metrics = {1.f / (float)w, 1.f / (float)h, (float)w, (float)h},
         .predication = {(pred_ok ? 2.0f : 1.0f), 0.f, 0.f, 0.f},
         .subsample_indices = {subsample_indices, subsample_indices, subsample_indices, 0.f},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_smaa_metrics), &metrics, sizeof(metrics)))
         return;
      // Metrics at VS+PS b1, bound here rather than through "DrawSMAA()" (which restores the slot): the T2x resolve reads them too
      ID3D11Buffer* const metrics_cb = gd.cb_smaa_metrics.get();
      native_device_context->VSSetConstantBuffers(1, 1, &metrics_cb);
      native_device_context->PSSetConstantBuffers(1, 1, &metrics_cb);

      // Reading the canvas as the target is safe: the chain samples the snapshot, never the canvas itself.
      ID3D11RenderTargetView* const output_rtv = (do_sharpen ? gd.tex_smaa_out_rtv.get() : canvas_rtv);
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = gd.mv.srv.get()};
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames.rtvs[frame_index & 1].get() : output_rtv), gd.srv_input_linear.get(), gd.srv_input.get(),
         (pred_ok ? gd.srv_pred.get() : nullptr) /*predication signal*/, nullptr /*metrics, bound above*/, (t2x ? &t2x_passes : nullptr));

      if (t2x)
      {
         gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, gd.mv.srv.get(), output_rtv, uint2{w, h}, device_data.default_blend_state.get(), t2x_history, frame_index);
      }

      // RCAS on the SMAA output, written into the canvas.
      if (do_sharpen)
      {
         DrawRCAS(native_device_context, device_data, gd.tex_smaa_out_srv.get(), canvas_rtv, g_rcas_sharpness);
      }
   }
#endif // ENABLE_SMAA

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& gd = GetGameDeviceData(device_data);

      const bool is_immediate = native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;

      // Hide HUD: cancel draws that run after the final color pass and target the same canvas. The render target test is
      // load-bearing: "everything after the tonemap" also swallows the present blit.
      if (g_hide_ui && is_immediate && !is_custom_pass && device_data.has_drawn_main_post_processing && gd.canvas_res)
      {
         ComPtr<ID3D11RenderTargetView> rtv;
         ComPtr<ID3D11Resource> rt;
         GetBoundRenderTarget(native_device_context, std::addressof(rtv), std::addressof(rt)); // com_ptr's operator& is not the address
         if (rt.get() == gd.canvas_res.get())
            return DrawOrDispatchOverrideType::Replaced;
      }

      // DLSS/FSR/Luma TAA/SMAA T2x: the scene's draws with motion vectors or jitter (see "SceneMotionVectors::DrawWithMotionVectors"),
      // and the fill and upscaler at its first post pass
      if (gd.mv.active && is_immediate && !gd.mv.scene_done)
      {
         // The scene's first post pass (the gather, or a final pass in gather-less chains): the upscaler runs right before it
         if (IsDofBloomGather(original_shader_hashes) || IsFinalColorPass(original_shader_hashes))
         {
            if (gd.mv.scene_open)
            {
#if DEVELOPMENT
               gd.mv.stats.ended_by = uint32_t(original_shader_hashes.pixel_shaders[0]);
#endif
               // The scene or a copy of it (same description, CopyResource compatible) among the pass's textures
               gd.mv_scene_copy.reset();
               gd.mv_scene_read_by_end = false;
               if (gd.mv.scene_color)
               {
                  com_ptr<ID3D11ShaderResourceView> srvs[8];
                  native_device_context->PSGetShaderResources(0, UINT(std::size(srvs)), &srvs[0]);
                  for (const auto& srv : srvs)
                  {
                     com_ptr<ID3D11Resource> resource;
                     if (srv)
                     {
                        srv->GetResource(&resource);
                     }
                     if (!resource || (resource != gd.mv.scene_color && !AreResourcesEqual(resource.get(), gd.mv.scene_color.get())))
                        continue;
                     if (resource == gd.mv.scene_color)
                     {
                        gd.mv_scene_read_by_end = true;
                     }
                     else if (!gd.mv_scene_copy)
                     {
                        gd.mv_scene_copy = resource;
                     }
                  }
               }
               EndScene(native_device, native_device_context, device_data);
            }
         }
         // The motion blur after the upscaler, not before it (it would get a blurred scene): held back, replayed at the scene's end
         else if (gd.mv.scene_open && IsSRActive(device_data) && !gd.mv_motion_blur.pending && ContainsPixelShader(original_shader_hashes, kMotionBlurHash, kMotionBlurHash_v281) &&
                  DeferMotionBlur(native_device, native_device_context, gd))
         {
            return DrawOrDispatchOverrideType::Replaced;
         }
         else if (!is_custom_pass && original_draw_dispatch_func && *original_draw_dispatch_func && (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex)
         {
            com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            com_ptr<ID3D11DepthStencilView> dsv;
            native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
            if (!gd.mv.scene_open && dsv)
            {
               OpenScene(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0], dsv.get());
            }
            if (gd.mv.scene_open)
            {
               const bool motion_vectors = SceneMotionVectors::DrawWithMotionVectors<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
               if (!motion_vectors)
               {
                  SceneMotionVectors::UnbindBlendedTarget(&gd.mv, native_device_context, rtvs, dsv.get());
               }
               const bool jitter = !motion_vectors && SceneMotionVectors::DrawWithJitter<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
#if DEVELOPMENT
               Mcp::Annotate(cmd_list_data, motion_vectors ? "mv" : (jitter ? "jitter" : "unpatched"));
               if (const SceneMotionVectors::MotionVectorReject reject = std::exchange(gd.mv.draw_reject, SceneMotionVectors::REJECT_COUNT); reject != SceneMotionVectors::REJECT_COUNT)
               {
                  Mcp::Annotate(cmd_list_data, "mv_reject", int(reject));
               }
#endif
               if (motion_vectors || jitter)
                  return DrawOrDispatchOverrideType::Replaced;
            }
         }
      }
      // Every draw without a patched shader: the game's own, if the last patched draw's are still bound
      if (is_immediate)
      {
         PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_vertex_shader);
         PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_pixel_shader);
      }

#if ENABLE_BLOOM
      // The gather is where the engine hands over its per-area Bloom_Scale, so it is where we take it. Once per
      // frame: a second capture would advance the ring twice and read a slot that is still in flight.
      if (g_luma_bloom_enable && is_immediate && !gd.bloom_scale_captured_this_frame && IsDofBloomGather(original_shader_hashes))
      {
         gd.bloom_scale_captured_this_frame = true;
         TrackBloomScale(native_device, native_device_context, &gd);
      }
#endif

      // Wrapper-build telemetry (warned in OnPresent) counts the pass from any context; the lookup runs only while it or the gate below needs it
      const bool final_pass_pending = is_immediate && !device_data.has_drawn_main_post_processing;
      const bool is_final_color_pass = (final_pass_pending || !gd.ever_matched_final_pass) && IsFinalColorPass(original_shader_hashes);
      if (is_final_color_pass)
      {
         gd.ever_matched_final_pass = true;
      }

      // The final color pass ends main post processing. Read the hash list before any early-out: is_custom_pass is
      // true for hash-replaced passes too. Gated on is_immediate (BL GOTY does the same).
      if (final_pass_pending && is_final_color_pass)
      {
         device_data.has_drawn_main_post_processing = true;

         // LumaSettings (b13) for the bloom and the grade, before any state cache: Core skips its upload for a draw we return Replaced
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);

         // Remember what this pass draws into: Hide UI needs the resource identity, SMAA needs the view. Captured
         // every frame because an indirect upgrade or a resolution change can swap the mirror.
         ComPtr<ID3D11RenderTargetView> canvas_rtv;
         GetBoundRenderTarget(native_device_context, std::addressof(canvas_rtv), std::addressof(gd.canvas_res));

         // The scene at t0, its alpha the linear depth SMAA predication reads
         gd.srv_scene.reset();
         native_device_context->PSGetShaderResources(0, 1, gd.srv_scene.put());

#if ENABLE_BLOOM
         // Luma bloom pyramid off the fp16 linear scene at t0, before the game's glow by construction (the halo is added later,
         // in the grade). Karis average first, so fireflies die spatially.
         gd.srv_luma_bloom.reset(); // DrawBloom AddRef's its mip 0 into this
         if (g_luma_bloom_enable && gd.srv_scene)
         {
            DrawStateStack<DrawStateStackType::FullGraphics> bloom_state;
            bloom_state.Cache(native_device_context, device_data.uav_max_count);

            ComPtr<ID3D11ShaderResourceView> srv_karis;
            DrawKarisAverage(native_device, native_device_context, device_data, gd.srv_scene.get(), srv_karis.put());
            if (srv_karis)
            {
               DrawBloom(native_device, native_device_context, device_data, srv_karis.get(), kBloomNMips, g_bloom_sigmas, gd.srv_luma_bloom.put());
            }

            bloom_state.Restore(native_device_context);
         }
         {
            // Bound every frame, null included: the composite is gated on LumaBloomEnable, not on the slot, and
            // dgVoodoo's placeholder would be sampled as garbage. The composite ADDS this.
            ID3D11ShaderResourceView* bloom_srv = gd.srv_luma_bloom.get();
            native_device_context->PSSetShaderResources(kLumaBloomSlot, 1, &bloom_srv);
         }
#endif

#if ENABLE_SMAA
         // Run the grade ourselves, then SMAA on its output, so the antialiasing lands before the HUD. Falls back to
         // a plain draw when the callback is unavailable (one frame without AA) rather than skipping the grade. On a
         // frame the upscaler already antialiased only RCAS runs.
         const bool antialias = (device_data.has_drawn_sr ? (g_rcas_sharpness > 0.f) : g_smaa_enable);
         if (antialias && original_draw_dispatch_func != nullptr && canvas_rtv && gd.canvas_res)
         {
            (*original_draw_dispatch_func)();
            // One state save and restore around the whole chain (its passes bind their own, b1 included)
            DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
            DrawStateStack<DrawStateStackType::Compute> compute_state;
            graphics_state.Cache(native_device_context, device_data.uav_max_count);
            compute_state.Cache(native_device_context, device_data.uav_max_count);
            RunPostFinalGradeSMAA(native_device, native_device_context, device_data, gd, gd.canvas_res.get(), canvas_rtv.get(), !device_data.has_drawn_sr);
            compute_state.Restore(native_device_context);
            graphics_state.Restore(native_device_context);
            return DrawOrDispatchOverrideType::Replaced; // we ran the original draw ourselves
         }
#endif
      }

      // Upscalers and SMAA T2x: the gather takes its DoF amount from the per pixel history at t1 (see "DrawDOFHistory"), drawn here so the slot goes
      // back to dgVoodoo's binding after it (its state cache would skip rebinding it)
      if (is_immediate && original_draw_dispatch_func && *original_draw_dispatch_func && IsDofBloomGather(original_shader_hashes))
      {
         if (ID3D11ShaderResourceView* const history = DrawDOFHistory(native_device, native_device_context, device_data))
         {
            com_ptr<ID3D11ShaderResourceView> game_srv;
            native_device_context->PSGetShaderResources(1, 1, &game_srv);
            native_device_context->PSSetShaderResources(1, 1, &history);
            // Core uploads none for a draw we replaced, and the gather reads LumaSettings (Luma bloom)
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
            (*original_draw_dispatch_func)();
            ID3D11ShaderResourceView* const restored = game_srv.get();
            native_device_context->PSSetShaderResources(1, 1, &restored);
            return DrawOrDispatchOverrideType::Replaced;
         }
      }

      return DrawOrDispatchOverrideType::None; // never cancel the original draw (the replacement is by hash)
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& gd = GetGameDeviceData(device_data);

      // DLSS/FSR: the history restarts after any frame it didn't draw (menus, loading, just picked); the selection and the motion
      // vector state are fixed here for the next frame (see "IsSRActive")
      gd.sr_active = LatchSRFrame(device_data);
      gd.mv_filled = false;
      // SMAA T2x runs on the upscalers' motion vectors and gives way to an upscaler. Turned off, its frames go, and the motion vectors
      // go as when no upscaler is picked.
      gd.t2x_phase = -1;
      const bool t2x_was_active = gd.t2x_active;
      gd.t2x_active = g_smaa_enable && g_smaa_t2x && !gd.sr_active;
      if (t2x_was_active && !gd.t2x_active)
      {
         gd.t2x_frames.Release();
         device_data.release_sr_resources = true;
      }
      gd.t2x_frames.ReleaseIfIdle(cb_luma_global_settings.FrameIndex, IDLE_RELEASE_FRAMES);
      // The uploads the buffer hooks missed while motion vectors were off make every earlier copy stale: the draws are uncopied (zero
      // motion) until the next
      const bool mv_active = IsSRActive(device_data) || gd.t2x_active || g_mv_enable;
      if (!gd.mv.active.exchange(mv_active) && mv_active)
      {
         gd.mv.constants.Restart();
      }
      // None picked: Core stopped the SR bridge's helper ("ReleaseResources"), our upscaler inputs and output go too. Recreated when an
      // upscaler is picked again (the helper takes seconds to start).
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false))
      {
         gd.sr_output_srv.reset();
         // The held back motion blur's copies (the scene and its depth, ~100 MB at 4K), only made while an upscaler runs
         gd.mv_motion_blur = {};
         if (!g_mv_enable && !gd.t2x_active)
         {
            gd.ReleaseDOFHistory();
            const std::unique_lock lock(gd.mv.mutex);
            gd.mv.ReleaseSceneResources();
            // The scene copy too (taken again at the next scene), so a resize after None doesn't keep the old one alive
            gd.mv_scene_srv.reset();
            gd.mv_scene_copy.reset();
            gd.mv_scene_copy_rtv.reset();
         }
      }
      // The pooled vc4 copies only the pool holds are free for the next ones, as many as the last frame asked for; without motion
      // vectors, none
      gd.mv.constants.TrimPool(gd.mv.active);
#if DEVELOPMENT
      gd.mv.stats.constants_pool = uint32_t(gd.mv.constants.pool.size());
#endif
      // The reactive masks go once the fill stopped writing them (DLSS, the masks off, SMAA), like SMAA's resources
      if (gd.mv.reactive_target && cb_luma_global_settings.FrameIndex - gd.mv.sr_reactive_frame > IDLE_RELEASE_FRAMES)
      {
         const std::unique_lock lock(gd.mv.mutex);
         gd.mv.ReleaseReactiveMasks();
      }
      // A scene no post pass ended ends here: its jitter must not reach the next frame's draws before its first mesh
      gd.mv.scene_open = false;
      gd.mv.scene_done = false;
      gd.mv.frame_ended = true;
      gd.mv.fill_pending = false;
      gd.mv_motion_blur.pending = false;
      // The DoF history continues only from a frame that drew it (menus, loading and frames without the gather restart it)
      gd.dof_history_valid = std::exchange(gd.dof_history_drawn, false);
      // -1 at native resolution, 0 with XeSS (Core biases the anisotropic samplers, all of the game's with the AF16x upgrade)
      SetTextureMipLodBias(nullptr, device_data, (IsSRActive(device_data) ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
#if DEVELOPMENT
      gd.mv.last_stats = std::exchange(gd.mv.stats, {});
      gd.last_motion_blur_replays = std::exchange(gd.motion_blur_replays, 0);
      gd.last_motion_blur_masked = std::exchange(gd.motion_blur_masked, 0);
      // "MV Debug View": Core's debug draw of the target, absolute values in pixels
      {
         const std::shared_lock lock(gd.mv.mutex);
         if (g_mv_debug_view && gd.mv.texture)
         {
            D3D11_TEXTURE2D_DESC desc = {};
            gd.mv.texture->GetDesc(&desc);
            debug_draw_auto_clear_texture = false;
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace;
            device_data.debug_draw_texture = gd.mv.texture.get();
            device_data.debug_draw_texture_format = desc.Format;
            device_data.debug_draw_texture_size = {desc.Width, desc.Height, 1, 1};
         }
         else if (g_sr_reactive_debug_view && gd.mv.reactive)
         {
            debug_draw_auto_clear_texture = false;
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::RedOnly;
            debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
            device_data.debug_draw_texture = gd.mv.reactive.get();
            device_data.debug_draw_texture_format = DXGI_FORMAT_R8_UNORM;
            device_data.debug_draw_texture_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y), 1, 1};
         }
         else if (device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == gd.mv.texture.get() || device_data.debug_draw_texture.get() == gd.mv.reactive.get()))
         {
            device_data.debug_draw_texture = nullptr;
         }
      }
#endif

      // --- Per-frame capture state, re-armed for the next frame ---
      gd.canvas_res.reset(); // do not hold a reference across frames: it would outlive a resize or a mirror swap
      gd.srv_scene.reset();  // recaptured at the final pass every frame; never hold it across one
#if ENABLE_BLOOM
      gd.bloom_scale_captured_this_frame = false; // re-arm the once-per-frame ring advance

      // --- Derived settings ---
      // The sole writer of the effective BloomIntensity. The UI only touches the raw slider and the enable flag; if it wrote
      // this field too, the two would fight while the slider is dragged.
      {
         auto& gs = cb_luma_global_settings.GameSettings;
         float effective = g_bloom_intensity;
         // Only while the Luma pyramid is the active bloom: with it off the vanilla glow already carries the engine's
         // area scale from inside the gather, so riding the scale on top would count it twice.
         if (g_luma_bloom_enable && gd.bloom_scale_live >= 0.f)
         {
            effective = g_bloom_intensity * std::clamp(gd.bloom_scale_live, 0.f, 4.f);
         }
         if (std::abs(gs.BloomIntensity - effective) > 1e-4f)
         {
            gs.BloomIntensity = effective;
            device_data.cb_luma_global_settings_dirty = true;
         }
      }
#endif

      // --- Feature-off releases, here rather than in the ImGui handler so they run on the render thread, never mid-frame ---
#if ENABLE_BLOOM
      // Core's DrawKarisAverage output (~66 MB at 4K) and DrawBloom's mip chains (~66 MB). Unconditional while off: resetting
      // empty entries is a few lookups.
      if (!g_luma_bloom_enable)
      {
         ReleaseKarisAverage(device_data);
         ReleaseBloom();
      }
#endif
#if ENABLE_SMAA
      // Also once SMAA stopped running (the upscaler antialiases every frame it draws); RCAS on the upscaler keeps the snapshot
      if (!g_smaa_enable || ++gd.smaa_idle_frames > IDLE_RELEASE_FRAMES)
      {
         // Unconditional while idle, as the bloom's above
         if (IsSRActive(device_data) && g_rcas_sharpness > 0.f)
         {
            gd.ReleaseLinearInputScratch();
            gd.ReleasePredicationScratch();
            gd.ReleaseSharpenScratch();
         }
         else if (gd.tex_input)
         {
            gd.ReleaseSMAAScratch();
            gd.smaa_w = gd.smaa_h = 0; // recreated on first use; the size latch must not claim anything is current
         }
         ReleaseSMAAIntermediates(device_data);
      }
      else
      {
         if (!g_smaa_predication && gd.tex_pred)
         {
            gd.ReleasePredicationScratch();
         }
         if (g_rcas_sharpness <= 0.f && gd.tex_smaa_out)
         {
            gd.ReleaseSharpenScratch();
         }
      }
#endif

      // --- One-shot wrapper-build telemetry (BL GOTY precedent) ---
      // The frame budget is warmup only: the menu runs the same pass, so a few frames are enough.
      constexpr uint32_t kBuildCheckFrame = 120;
      if (gd.frames_presented < kBuildCheckFrame && ++gd.frames_presented == kBuildCheckFrame && !gd.ever_matched_final_pass)
      {
         reshade::log::message(reshade::log::level::warning,
            "[Luma] MOHA: no keyed final color pass seen after warmup -- the dgVoodoo build is probably neither 2.87.3/2.87.5/2.87.6 nor 2.81.3, so every shader replacement is inactive (re-dump the shaders for it).");
      }
   }

   void LoadConfigs() override
   {
      // Grade sliders (cb_luma_global_settings_dirty is already true at init -> uploaded on first frame).
      reshade::get_config_value(nullptr, NAME, "Exposure", cb_luma_global_settings.GameSettings.Exposure);
      reshade::get_config_value(nullptr, NAME, "Saturation", cb_luma_global_settings.GameSettings.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", cb_luma_global_settings.GameSettings.HighlightsDesaturation);
#if ENABLE_BLOOM
      // The RAW slider; OnPresent derives GameSettings.BloomIntensity from it (see the sole-writer block there).
      // Inside the guard because it drives the Luma pyramid alone: with no pyramid there is nothing for it to scale.
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", g_bloom_intensity);
      cb_luma_global_settings.GameSettings.BloomIntensity = g_bloom_intensity; // until the first Present
      reshade::get_config_value(nullptr, NAME, "LumaBloomEnable", g_luma_bloom_enable);
      cb_luma_global_settings.GameSettings.LumaBloomEnable = (g_luma_bloom_enable ? 1.f : 0.f); // mirror to both shaders
#if DEVELOPMENT
      // Loaded only where its UI exists: a value a DEV session left in the ini must not silently steer Publishing.
      reshade::get_config_value(nullptr, NAME, "BloomThreshold", cb_luma_global_settings.GameSettings.BloomThreshold);
#endif
#endif
      reshade::get_config_value(nullptr, NAME, "Contrast", cb_luma_global_settings.GameSettings.Contrast);
      reshade::get_config_value(nullptr, NAME, "Dithering", cb_luma_global_settings.GameSettings.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", cb_luma_global_settings.GameSettings.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", cb_luma_global_settings.GameSettings.VideoAutoHDRBoost);
#if ENABLE_SMAA
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
#if DEVELOPMENT
      // Loaded only where their UI exists: a value a DEV session left in the ini must not silently steer Publishing.
      reshade::get_config_value(nullptr, NAME, "SMAAPredication", g_smaa_predication);
      reshade::get_config_value(nullptr, NAME, "SMAAPredicationTolerance", g_smaa_pred_tolerance);
#endif
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
#endif
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
#if ENABLE_SMAA
      ImGui::SeparatorText("Anti-Aliasing");
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: shown off, the saved choice is kept
      const bool sr_active = IsSRActive(device_data);
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Adds SMAA anti-aliasing (the game has none of its own; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable || sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_active);
      ImGui::EndDisabled();
      if (g_smaa_enable || sr_active)
      {
#if DEVELOPMENT
         // Predication is not a preference: it only relaxes the edge threshold back to base ULTRA on geometry and
         // never below, so off is strictly worse. Kept as a bisect switch for devs, shipped on and out of sight.
         ImGui::BeginDisabled(sr_active);
         DrawSettingCheckbox("SMAA Predication", "SMAAPredication", &g_smaa_predication, true, "Finds edges by geometry (scene depth) instead of by brightness alone.\nKeeps textures sharp while still antialiasing real silhouettes.");
         DrawSettingSlider("SMAA Predication Tolerance", "SMAAPredicationTolerance", &g_smaa_pred_tolerance, 0.02f, 0.002f, 0.2f, "How far a surface may deviate from its local plane before it counts as an edge,\nas a fraction of view depth. Lower = more edges. This is the calibration lever,\nnot the SMAA threshold. Logarithmic: the parameter is relative.", "%.3f", ImGuiSliderFlags_Logarithmic);
         ImGui::Checkbox("SMAA Predication Debug View", &g_smaa_pred_debug);
         if (ImGui::IsItemHovered())
         {
            ImGui::SetTooltip("Show the predication mask (red) instead of the frame.\nWant: black on flat surfaces, red across silhouettes.\nAll red = tolerance too low (predication is doing nothing).\nAll black = too high (silhouettes never regain sensitivity).");
         }
         ImGui::EndDisabled();
#endif

         DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      }
#endif

      // --- Grade (read in Luma_MOHA_Tonemap.hlsl via LumaSettings.GameSettings). HDR tonemap path only except
      // Exposure, which is applied scene-referred on the vanilla SDR path as well. ---
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;
      ImGui::SeparatorText("Grade");

      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f,
         "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");

#if ENABLE_BLOOM
      ImGui::SeparatorText("Bloom");
      if (DrawSettingCheckbox("Luma Bloom Enable", "LumaBloomEnable", &g_luma_bloom_enable, true, "Replaces the game's bloom with a wider, softer HDR bloom."))
      {
         gs.LumaBloomEnable = (g_luma_bloom_enable ? 1.f : 0.f);
      }

      // Everything below drives the Luma pyramid and nothing else, so it all greys out with it: no slider here
      // can reach the game's own glow.
      ImGui::BeginDisabled(!g_luma_bloom_enable);

      // Raw slider only: the effective value is derived in "OnPresent", its sole writer.
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &g_bloom_intensity, gs_def.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

#if DEVELOPMENT
      DrawSettingSlider("Bloom Threshold", "BloomThreshold", &gs.BloomThreshold, gs_def.BloomThreshold, 0.f, 4.f, "Linear scene brightness where bloom starts. 1.0 is where the game's own bright-pass sits,\nand the scene peaks around 3.9, so only real light sources glow.\nNear 0 the whole scene glows — that is the failure mode, not a setting.", "%.2f");

      {
         // Says at a glance whether the capture ever succeeded, and whether the engine actually authors this per
         // area: a scale_live that never moves between locations means the mechanism is inert by construction.
         ImGui::Text("  scale_live %.4f (-1 = not captured) | effective %.4f", GetGameDeviceData(device_data).bloom_scale_live, gs.BloomIntensity);
      }
#endif // DEVELOPMENT
      ImGui::EndDisabled();
#endif // ENABLE_BLOOM

      ImGui::SeparatorText("Effects");
      // Read in Video_0x1AAC12AD.ps_5_0.hlsl. Inert in SDR by construction (peak == paper white there makes
      // PumboAutoHDR an identity), so no display-mode gate is needed on either side.
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &gs.VideoAutoHDREnable, gs_def.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");

      ImGui::BeginDisabled(gs.VideoAutoHDREnable <= 0.5f);
      DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &gs.VideoAutoHDRBoost, gs_def.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      ImGui::EndDisabled();

      DrawSettingCheckbox("Dithering", "Dithering", &gs.Dithering, gs_def.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      ImGui::Checkbox("Hide Gameplay UI", &g_hide_ui); // Session-only: a stuck "on" would look like a broken HUD.
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }
   }

#if DEVELOPMENT
   void DrawImGuiDevSettings(DeviceData& device_data) override
   {
      ImGui::SeparatorText("Motion Vectors (DLSS/FSR)");
      ImGui::Checkbox("MV Enable (without an upscaler)", &g_mv_enable);
      ImGui::Checkbox("MV Force Jitter", &g_mv_force_jitter);
      ImGui::Checkbox("MV Debug View", &g_mv_debug_view);
      ImGui::Checkbox("FSR Reactive Mask", &g_sr_reactive_enable);
      ImGui::Checkbox("FSR Reactive Debug View", &g_sr_reactive_debug_view);
      ImGui::Checkbox("DoF History (DLSS/FSR)", &g_dof_history_enable);
   }
#endif

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Medal of Honor: Airborne\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, HDR bloom and SMAA (with T2x), plus 16x anisotropic filtering.\n"
         "It runs through dgVoodoo2 (DirectX 9 -> 11).\n"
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
                  "\nAMD FidelityFX (RCAS + FSR 3)"
                  "\nNVIDIA NGX (DLSS)"
                  "\nIntel XeSS"
                  "\ndgVoodoo2 by Dege (DirectX 9 -> 11 wrapper, required)");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      const char* project_name = PROJECT_NAME;
      const char* cleared_project_name = (project_name[0] == '_') ? (project_name + 1) : project_name;

      uint32_t mod_version = 1;
      Globals::SetGlobals(cleared_project_name, "Medal of Honor Airborne Luma HDR mod", "", mod_version);
      // Finished: Publishing drops the "proceed at your own risk" warning WorkInProgress raises.
      Globals::DEVELOPMENT_STATE = Globals::ModDevelopmentState::Finished;

      // scRGB fp16 swapchain (the game's backbuffer is 8-bit).
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;

      // Exclusive fullscreen -> borderless. "force_borderless" is what matters on top of the core default: it
      // covers LEAVING fullscreen too, so the window cannot come back with a title bar after alt-tab (TW2).
      prevent_fullscreen_state = true;
      force_borderless = true;

      // Two families clip the HDR signal, both upgraded INDIRECTLY (a mirror substituted at bind): changing a
      // dgVoodoo resource's creation format breaks the translator's bookkeeping, black screen even in menus (MEA
      // class). The canvas is r8g8b8a8_typeless; the DoF/bloom chain is r16g16b16a16_typeless the game VIEWS as
      // unorm, so writes clamped at 1.0. Keyed by FORMAT, not by shader hash: blits (0xE64861E9) interleave with the
      // blurs and the last writer before the grade is a blit. The size filters are load-bearing too: 2 GB here, and
      // TW2 hit bad_alloc at 4K on a broad list.
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      enable_indirect_texture_format_upgrades = true; // creation-time mirrors, substituted at bind (BL2/TW2 scheme)
      enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectDependencies;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_typeless,     // dgVoodoo's D3D9 backbuffer surface (the LDR canvas)
         reshade::api::format::r16g16b16a16_typeless, // DoF/bloom gather, blur and blit targets, viewed as unorm
      };
      // "No1Px" is mandatory under dgVoodoo (BL2): the wrapper binds 1x1 placeholders in every unused sampler slot
      // and a 1x1 trivially passes the aspect filter, so Core would mirror those too (and assert in DEVELOPMENT).
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;

      // AF16x, an addition rather than an upgrade: the 2007 video menu has no anisotropic option at all. The
      // load-bearing line is "force_upgrade_linear_samplers": Core otherwise rewrites only ANISOTROPIC samplers and
      // this wrapper binds none (TW2 census), which made mode 4 alone a no-op there. Mip LOD bias 0 without an
      // upscaler (it would buy shimmer), see OnPresent.
      enable_samplers_upgrade = true; // boot-time only (cannot be changed after device creation)
      samplers_upgrade_mode = 4;
      force_upgrade_linear_samplers = true;

      game = new MedalOfHonorAirborne();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      MedalOfHonorAirborne::SetEvents(false);
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   return TRUE;
}
