// Mass Effect 2 (2010) Luma HDR mod: UE3, 32-bit, DX9 -> D3D11 via dgVoodoo2. 2.87.3 (2.87.5 and 2.87.6 emit the same)
// and 2.81.3 are keyed. The game has no depth SRV and no motion vectors of its own: the upscalers' are built by patched
// shaders (see "MotionVectorPatches.h"), as in ME1.

// No auto-debugger MessageBox: it's invisible under borderless and blocks the loader (ReShade error 1114), as in ME1.
#define DISABLE_AUTO_DEBUGGER 1

#define GAME_MASS_EFFECT_2 1

#define GEOMETRY_SHADER_SUPPORT 0
// Core's "SceneMotionVectors" patches shaders from their creation bytecode
#define LUMA_PATCH_BYTECODE_SYNC 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// A "Super Resolution" choice next to the SR bridge's DLSS, FSR and XeSS, drawn in process on any GPU
#define ENABLE_LUMA_TAA 1
// The game ships no AA at all, so SMAA adds rather than replaces. Core auto-registers the 6 "SMAA ..." passes.
#define ENABLE_SMAA 1
#define ENABLE_RCAS 1
// SMAA's area texture without the U-shape smoothing (see "SMAA_AreaTex_SharpU.h")
#define SMAA_SMOOTH_U_SHAPES 0
// Replaces the game's quarter-res bright-pass glow, which the replaced gather then stops writing. Core registers the 4
// "Bloom ..." passes from "Luma_Bloom_impl.hlsl".
#define ENABLE_BLOOM 1
// SMAA runs after the finishing pass through the post-draw callback. Outside DEVELOPMENT only this define makes
// "original_draw_dispatch_func" non-null; without it the callback never fires.
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1

#include "..\..\Core\core.hpp"
#include "MotionVectorPatches.h"
#include "..\..\Core\includes\patched_draws.h"
#include <shellapi.h> // ShellExecuteA for About links (system() hangs the render thread in exclusive fullscreen)

// Pass hashes under dgVoodoo 2.87.x (ps_5_0). Replacements are bound by the hashes in their file names, so only the passes
// the C++ keys on need a constant.
static constexpr uint32_t kUberPostFilmicHash = 0xDB1022A7;  // UberPostProcessBlend + Hejl filmic curve (live perm)
static constexpr uint32_t kUberPostHash = 0x88CBF48C;        // same pass, tonemap-less perm (hard clip)
static constexpr uint32_t kMaterialHash = 0x277DA7AE;        // BioSceneEffect: vignette only (film grain off)
static constexpr uint32_t kMaterialGrainHash = 0xCF0CB35A;   // BioSceneEffect: vignette + film grain
static constexpr uint32_t kDofBloomGatherHash = 0x565795ED;  // DOFAndBloomGather, 16 taps (QualityBloom=TRUE)
static constexpr uint32_t kDofBloomGather4Hash = 0x3BEE36AD; // DOFAndBloomGather, 4 taps (QualityBloom=FALSE)
static constexpr uint32_t kGammaCorrectionHash = 0x0160196C; // UE3 FGammaCorrection, in the dump but not seen drawing

// The same passes under dgVoodoo 2.81.3 (ps_4_0, so different hashes). They match their 2.87.x twins apart from register
// numbering, "centroid" and rcp versus div.
static constexpr uint32_t kUberPostFilmicHash_v281 = 0x9EE2F5B0;
static constexpr uint32_t kUberPostHash_v281 = 0xD95F610B;
static constexpr uint32_t kMaterialHash_v281 = 0xFEC7717C;
static constexpr uint32_t kMaterialGrainHash_v281 = 0xEA297C13;
static constexpr uint32_t kDofBloomGatherHash_v281 = 0xE5D70519;
static constexpr uint32_t kDofBloomGather4Hash_v281 = 0xD4C3E9E1;
static constexpr uint32_t kGammaCorrectionHash_v281 = 0x87D136D3;

// The scene's first post passes, which end the motion vector frame (the upscaler runs right before them). The gather normally comes
// first; the others end gather-less or uber-less chains. The engine's scene copy (0x088F76F5) is a generic blit, so it's not one: the
// end pass's read of the copy is handled by "mv_scene_copy".
static constexpr uint32_t kScenePostHashes[] = {
   kDofBloomGatherHash,
   kDofBloomGatherHash_v281,
   kDofBloomGather4Hash,
   kDofBloomGather4Hash_v281,
   kUberPostFilmicHash,
   kUberPostFilmicHash_v281,
   kUberPostHash,
   kUberPostHash_v281,
   kMaterialHash,
   kMaterialHash_v281,
   kMaterialGrainHash,
   kMaterialGrainHash_v281,
   kGammaCorrectionHash,
   kGammaCorrectionHash_v281,
   // UE3 motion blur (not seen drawing), hashed from the shader cache with "dgv_hashgen"
   0x846253E2, // FMotionBlur, dynamic velocity only
   0x8A60DD87, // ... 2.81.3
   0xE38578FB, // FMotionBlur, camera reprojection + static and dynamic velocity
   0x47337210, // ... 2.81.3
};

// Motion vectors for the upscaler (the game renders none, see MotionVectorPatches.h): the scene's draws into the fp16 scene draw with
// patched shaders (Core's "SceneMotionVectors") that also write an extra target, the vertex shader's second run reading the draw's
// previous frame vc4.
using SceneMotionVectors::PixelShaderPatch;
#if DEVELOPMENT
static float g_sr_reactive_scale = 1.f;      // FSR reactive mask: the additive draws' reactivity, scaled (AMD's default 1)
static float g_sr_reactive_threshold = 0.5f; // The alpha blended draws': under it 0, over it 0.9 (AMD's 0.2)
static bool g_mv_enable = false;
static bool g_mv_debug_view = false;
static bool g_mv_force_jitter = false;   // The projection jitter without an upscaler
static bool g_mv_disable_jitter = false; // No projection jitter under the upscaler (A/B of jitter-dependent artifacts)
static bool g_sr_reactive_debug_view = false;
static bool g_sr_reactive_enable = true;
#else
static constexpr float g_sr_reactive_scale = 1.f;
static constexpr float g_sr_reactive_threshold = 0.5f;
static constexpr bool g_mv_enable = false;
static constexpr bool g_mv_force_jitter = false;
static constexpr bool g_mv_disable_jitter = false;
static constexpr bool g_sr_reactive_enable = true;
#endif
// SMAA's and the reactive masks' resources go after this many presents without their pass (the upscaler antialiasing, see
// "OnPresent"): ~5 s, so menus and loading screens between upscaled frames, which run SMAA, don't recreate them each time
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

// User settings, persisted in the [Luma] config section (LoadConfigs) unless noted otherwise.
static bool g_hide_ui = false; // Session-only, never persisted: a stuck "on" would look like a broken HUD
#if ENABLE_SMAA
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false; // SMAA T2x: a two phase jitter and the previous frame, through the upscalers' motion vectors
// Not persisted, live through the dev MCP only. Predication is a bisect switch: on geometry it relaxes the threshold back
// to base ULTRA, never below, so off is only worse. The tolerance is the plane deviation counted as a full edge, as a
// fraction of view depth.
static bool g_smaa_predication = true;
static float g_smaa_pred_tolerance = 0.02f;
// RCAS on the SMAA or upscaler output, opt-in as in ME1, BL2 and TW2: sharpening is a preference. 0 is off (see
// "tex_smaa_out").
static float g_rcas_sharpness = 0.f;
#endif

#if ENABLE_BLOOM
// Luma bloom pyramid mip 0 for the uber replacements, clear of t0 (scene) and t1 (blur), the only slots they declare.
static constexpr uint32_t kLumaBloomSlot = 6;
// ME1's sigmas, one per mip, the count taken from the array so the two cannot drift. The pyramid is energy-preserving, so
// the "BloomScaleLive" gain alone makes Bloom Intensity 1 vanilla strength; the wider shape is deliberate.
static float g_bloom_sigmas[] = {1.5f, 2.f, 2.f, 2.f, 1.f, 0.5f};
// Mirrored into "GameSettings.LumaBloomEnable" for the uber's composite and the replaced gather, which stops writing the
// vanilla glow: one switch swaps the blooms.
static bool g_luma_bloom_enable = true;
#endif

struct MassEffect2GameDeviceData final : public GameDeviceData
{
   bool has_drawn_uber = false;
   // A canvas is display-mapped, encoded and pre-scaled: by the material, the material-less display map or the
   // gamma pass. Also what the gamma replacement is told, so it never maps a finished canvas twice.
   bool has_finished_canvas = false;

   // Wrong-wrapper guard (ME1's shape). Every replacement is bound by a hash of dgVoodoo's output: any build other than
   // 2.87.3, 2.87.5, 2.87.6 or 2.81.3 re-hashes all of them and the mod goes inactive without an error. Reported after warmup
   // (see "OnPresent"). Sticky across frames, unlike the latches above.
   bool ever_matched_keyed_pass = false;
   uint32_t frames_presented = 0; // counts up to the check frame, then stops

   // ---- DLAA / FSR 3 Native AA / Luma TAA with motion vectors and jitter from patched shaders (Core's "SceneMotionVectors", one
   // per-draw buffer: dgVoodoo's vc4) ----
   // DLSS and FSR run in the x64 helper of Core's SR bridge (the game is 32-bit, see "SRBridge.h"), Luma TAA in process.
   // "IsSRActive", taken at present: Core's "Super Resolution" selection changes after it, mid frame for the draws
   bool sr_active = false;
   // RGB only writes (see "GetRGBBlendState"): the upscaler's output and SMAA T2x's resolve keep their target's alpha
   com_ptr<ID3D11BlendState> rgb_blend_state;
   // The upscaler's output goes back into the scene (or its copy, see "mv_scene_copy") without its alpha (the linear depth the post
   // passes read), drawn from this view of it
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;
   // Motion vectors and jitter this frame (an upscaler or the DEV toggle, set at present) and their state machine (Core's)
   SceneMotionVectors::State mv;
   bool mv_filled = false; // The fill wrote this frame's motion vectors (reset at present)
   // The upscaler drew the last frame: only then the scene jitters (frames it skips would reach the screen jittered)
   bool mv_jitter_allowed = false;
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
#if ENABLE_SMAA
   // SMAA T2x (see "RunPostMaterialSMAA"), set at present for the whole frame like "sr_active". The scene jitters only after a
   // frame the resolve ran. The phase is chosen when the scene opens, -1 if it didn't jitter.
   bool t2x_active = false;
   int t2x_phase = -1;
   SMAAT2xFrames t2x_frames;
#endif
#if DEVELOPMENT
   // The last complete frame's state, the MCP's "frame.*" counters, taken at present before the per-frame resets. "t2x_phase" is
   // the phase + 1 (0: no jitter).
   struct FrameSnapshot
   {
      uint32_t uber_ran = 0, uber_draws = 0, uber_hash = 0;
      uint32_t canvas_finished = 0, display_mapped = 0, gamma_ran = 0;
      uint32_t smaa_width = 0, smaa_height = 0;
      uint32_t sr_active = 0, t2x_active = 0, t2x_phase = 0, mv_filled = 0, mv_jitter_allowed = 0, has_drawn_sr = 0;
   };
   FrameSnapshot last_frame;
   // The uber permutation drawn last (survives a frame without one, such as a menu) and this frame's uber draw count
   uint32_t uber_perm_hash = 0;
   uint32_t uber_draws = 0;
   bool display_mapped_this_frame = false;
   bool gamma_drawn_this_frame = false;
#endif

   // The canvas finished this frame, from the finishing pass' bound RTV: Hide UI tests later draws against it, and SMAA
   // runs on it. Released every present.
   ComPtr<ID3D11Resource> canvas_res;

   // The uber's target until a canvas is finished: a later draw into it while it's still set marks a material-less frame.
   ComPtr<ID3D11Resource> uber_rt_res;
   ComPtr<ID3D11Texture2D> tex_display_map;
   ComPtr<ID3D11ShaderResourceView> srv_display_map;

#if ENABLE_SMAA || ENABLE_BLOOM
   // The game's fp16 scene from the uber draw's t0: the bloom source, and its alpha carries the linear depth SMAA
   // predication reads. Released every present.
   ComPtr<ID3D11ShaderResourceView> srv_scene;
#endif

   // Deferred constant buffer readback (ME1, MoHA, MELE): copy at the draw, then Map the copy from a few captures earlier
   // without waiting, as a blocking Map would stall the GPU every frame. Outside "ENABLE_BLOOM" as in ME1 and MoHA: only
   // the members below cost anything.
   struct DeferredCBRing
   {
      static constexpr uint32_t kSlots = 3;
      ComPtr<ID3D11Buffer> staging[kSlots];
      uint32_t bytes = 0;
      uint32_t writes = 0;
      // One advance per frame, re-armed at present: a second capture would evict the oldest slot before the GPU is done,
      // so the non-blocking Map would never land. The gather draws more than once per frame in some scenes.
      bool advanced_this_frame = false;
   };

#if ENABLE_BLOOM
   // The gather's BloomScale (cb4[11].x), per post-process volume. The uber needs it but a different pass reads it, so it
   // travels through "GameSettings.BloomScaleLive" a few frames late.
   DeferredCBRing bloom_cb_ring;
   float bloom_scale_live = 0.f;
   // Validity is a flag, not the sign of the value: BloomScale 0 is a real reading (vanilla bloom off in that volume)
   // and must reach the shader, or the pyramid keeps glowing on the previous zone's gain.
   bool bloom_scale_valid = false;

   // A reference to Core's "DrawBloom" mip 0 (the chain is Core's, see "ReleaseBloom"). Rebuilt every frame the feature
   // is on, released every present.
   ComPtr<ID3D11ShaderResourceView> srv_luma_bloom;
#endif

#if ENABLE_SMAA
   // ---- SMAA (ME1's shape, see "RunPostMaterialSMAA") ----
   // Metrics CB (b1, "CB::SmaaMetrics"), written every SMAA frame (T2x's phase changes per frame).
   com_ptr<ID3D11Buffer> cb_smaa_metrics;
   // Canvas size every resource below was created for (Core's SMAA intermediates track their own). A change releases them
   // all at once; each is then recreated on first use.
   uint32_t scratch_w = 0, scratch_h = 0;
   uint32_t smaa_idle_frames = 0; // Presents since SMAA last ran
   // SRV-readable snapshot of the canvas; the chain writes the canvas, so it must sample this copy instead.
   ComPtr<ID3D11Texture2D> tex_input;
   ComPtr<ID3D11ShaderResourceView> srv_input;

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

   // RCAS. The intermediate exists only while sharpening is on: with the slider at 0 the SMAA chain renders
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

   // Turning the feature off (or the upscaler antialiasing) gives the address space back: ~132 MB at 4K here, plus Core's
   // SMAA intermediates. The 4 GB ceiling matters even though ME2Game.exe is large address aware (0x0122).
   void ReleaseSMAAScratch()
   {
      srv_input.reset();
      tex_input.reset();
      ReleasePredicationScratch();
      ReleaseSharpenScratch();
   }
#endif
};

class MassEffect2Game final : public Game
{
   static MassEffect2GameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<MassEffect2GameDeviceData*>(device_data.game);
   }
   static const MassEffect2GameDeviceData& GetGameDeviceData(const DeviceData& device_data)
   {
      return *static_cast<const MassEffect2GameDeviceData*>(device_data.game);
   }

   // Pass identity by hash, folding both dgVoodoo builds (ME1's shape). Each "Is*Pass" test also folds every permutation
   // of its pass: an unmatched one would skip the HDR, SMAA and Hide UI hooks on that frame, as it did in TW2.
   static bool ContainsPixelShader(const ShaderHashesList<OneShaderPerPipeline>& hashes, uint32_t hash, uint32_t hash_v281)
   {
      return hashes.Contains(hash, reshade::api::shader_stage::pixel) || hashes.Contains(hash_v281, reshade::api::shader_stage::pixel);
   }

#if DEVELOPMENT
   // Which of the four uber hashes matched, for the MCP counters: the dgVoodoo build decides whether the 2.87.x or the
   // 2.81.3 twin is live, so the raw hash is worth reporting rather than just the permutation.
   static uint32_t MatchedUberHash(const ShaderHashesList<OneShaderPerPipeline>& hashes)
   {
      if (hashes.Contains(kUberPostFilmicHash, reshade::api::shader_stage::pixel))
         return kUberPostFilmicHash;
      if (hashes.Contains(kUberPostFilmicHash_v281, reshade::api::shader_stage::pixel))
         return kUberPostFilmicHash_v281;
      if (hashes.Contains(kUberPostHash, reshade::api::shader_stage::pixel))
         return kUberPostHash;
      if (hashes.Contains(kUberPostHash_v281, reshade::api::shader_stage::pixel))
         return kUberPostHash_v281;
      return 0;
   }
#endif

   static bool IsUberPass(const ShaderHashesList<OneShaderPerPipeline>& hashes)
   {
      return ContainsPixelShader(hashes, kUberPostFilmicHash, kUberPostFilmicHash_v281) || ContainsPixelShader(hashes, kUberPostHash, kUberPostHash_v281);
   }

   // The BioSceneEffect material, the frame's last color pass: its render target is the present blit's source, so on a
   // normal frame the canvas capture and SMAA key on it rather than on the uber.
   static bool IsMaterialPass(const ShaderHashesList<OneShaderPerPipeline>& hashes)
   {
      return ContainsPixelShader(hashes, kMaterialHash, kMaterialHash_v281) || ContainsPixelShader(hashes, kMaterialGrainHash, kMaterialGrainHash_v281);
   }

   // UE3 FGammaCorrection: a scene pass too, never HUD, so neither Hide UI nor the material-less map may take it.
   static bool IsGammaCorrectionPass(const ShaderHashesList<OneShaderPerPipeline>& hashes)
   {
      return ContainsPixelShader(hashes, kGammaCorrectionHash, kGammaCorrectionHash_v281);
   }

   // The frame's canvas is finished: whoever finished it owns "canvas_res" (Hide UI and SMAA key on it) and retires the
   // uber's target, so the material-less finisher cannot fire again on the same frame. Also sets Core's per-frame
   // "has_drawn_main_post_processing", which Core clears at every present.
   static void ClaimFinishedCanvas(DeviceData& device_data, ID3D11RenderTargetView* canvas_rtv)
   {
      auto& gd = GetGameDeviceData(device_data);
      device_data.has_drawn_main_post_processing = true;
      gd.has_finished_canvas = true;
      gd.uber_rt_res.reset();
      gd.canvas_res.reset();
      if (canvas_rtv)
         canvas_rtv->GetResource(gd.canvas_res.put());
   }

   // The resource behind the currently bound RTV 0, or null: the uber target capture and Hide UI's canvas test.
   static ComPtr<ID3D11Resource> GetBoundRenderTargetResource(ID3D11DeviceContext* native_device_context)
   {
      ComPtr<ID3D11Resource> res;
      ComPtr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, rtv.put(), nullptr);
      if (rtv)
         rtv->GetResource(res.put());
      return res;
   }

#if ENABLE_BLOOM
   // UE3 DOFAndBloomGather, both tap counts. Replaced (it owns the vanilla glow's only off switch) and read for the
   // engine's BloomScale.
   static bool IsDofBloomGather(const ShaderHashesList<OneShaderPerPipeline>& hashes)
   {
      return ContainsPixelShader(hashes, kDofBloomGatherHash, kDofBloomGatherHash_v281) || ContainsPixelShader(hashes, kDofBloomGather4Hash, kDofBloomGather4Hash_v281);
   }
#endif

   // "row_count" consecutive rows of the bound PS b4 (dgVoodoo's constant mirror) from the copy made "kSlots" - 1 captures
   // ago, all from one slot: one capture and one Map, deferred so the Map never stalls. "out" is written only on success.
   // False when there is nothing to read yet: fresh ring, failed allocation or a slot still in flight.
   static bool ReadCB4RowsDeferred(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context,
      MassEffect2GameDeviceData::DeferredCBRing& ring, uint32_t first_row, uint32_t row_count, float* out)
   {
      ComPtr<ID3D11Buffer> cb;
      native_device_context->PSGetConstantBuffers(4, 1, cb.put());
      if (!cb)
         return false;
      D3D11_BUFFER_DESC bd = {};
      cb->GetDesc(&bd);
      if (bd.ByteWidth < (first_row + row_count) * 16)
         return false;

      if (ring.bytes != bd.ByteWidth)
      {
         D3D11_BUFFER_DESC sd = {};
         sd.ByteWidth = bd.ByteWidth;
         sd.Usage = D3D11_USAGE_STAGING;
         sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
         for (auto& s : ring.staging)
         {
            s.reset();
            if (FAILED(native_device->CreateBuffer(&sd, nullptr, s.put())))
            {
               for (auto& r : ring.staging) // drop a partial allocation rather than run on half a ring
                  r.reset();
               ring.bytes = 0;
               return false;
            }
         }
         ring.bytes = bd.ByteWidth;
         ring.writes = 0;
      }

      if (ring.advanced_this_frame)
         return false; // see "DeferredCBRing::advanced_this_frame"

      constexpr uint32_t kSlots = MassEffect2GameDeviceData::DeferredCBRing::kSlots;
      native_device_context->CopyResource(ring.staging[ring.writes % kSlots].get(), cb.get());
      ring.writes++;
      ring.advanced_this_frame = true;
      if (ring.writes < kSlots)
         return false; // nothing old enough to read yet

      // The next slot to be overwritten is the oldest: the copy issued "kSlots" - 1 captures ago.
      ID3D11Buffer* oldest = ring.staging[ring.writes % kSlots].get();
      D3D11_MAPPED_SUBRESOURCE mapped = {};
      if (FAILED(native_device_context->Map(oldest, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) || mapped.pData == nullptr)
         return false; // still in flight; try again next frame rather than blocking
      std::memcpy(out, (const uint8_t*)mapped.pData + (size_t)first_row * 16, (size_t)row_count * 16);
      native_device_context->Unmap(oldest, 0);
      return true;
   }

#if ENABLE_BLOOM
   // The pyramid off the fp16 linear scene, bound at "kLumaBloomSlot" for the uber, which composites the glow. Karis
   // average first, so fireflies die spatially (only an upscaler antialiases temporally).
   static void BindLumaBloom(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11ShaderResourceView* srv_scene)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.srv_luma_bloom.reset(); // DrawBloom AddRef's its mip 0 into this
      // Readiness gate: both Core helpers reach their shaders with ".at()", which throws until the async loader or a dev
      // live reload has compiled them.
      if (g_luma_bloom_enable && srv_scene != nullptr &&
          HasShaders(device_data.native_pixel_shaders, CompileTimeStringHash("Bloom Prefilter PS"), CompileTimeStringHash("Bloom Downsample PS"), CompileTimeStringHash("Bloom Upsample PS")) && HasShaders(device_data.native_vertex_shaders, CompileTimeStringHash("Bloom VS")) && HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("Karis Average CS")))
      {
         DrawStateStack<DrawStateStackType::FullGraphics> bloom_state;
         bloom_state.Cache(native_device_context, device_data.uav_max_count);

         ComPtr<ID3D11ShaderResourceView> srv_karis;
         DrawKarisAverage(native_device, native_device_context, device_data, srv_scene, srv_karis.put());
         // The sigmas are in mip texels: resolution independent.
         if (srv_karis)
            DrawBloom(native_device, native_device_context, device_data, srv_karis.get(), (int)std::size(g_bloom_sigmas), g_bloom_sigmas, gd.srv_luma_bloom.put());

         bloom_state.Restore(native_device_context);
      }
      // Bound every time, null included: the composite adds it, gated on "LumaBloomEnable" rather than on the slot, and
      // would otherwise sample dgVoodoo's 1x1 placeholder as garbage.
      ID3D11ShaderResourceView* bloom_srv = gd.srv_luma_bloom.get();
      native_device_context->PSSetShaderResources(kLumaBloomSlot, 1, &bloom_srv);
   }
#endif // ENABLE_BLOOM

   // ---- DLAA / FSR 3 Native AA / Luma TAA (ME1's glue: vc4 layout in "MotionVectorPatches", the state machine in Core's
   // "SceneMotionVectors") ----
   // c0-c3, row vectors
   static constexpr size_t VIEW_PROJECTION_OFFSET = MotionVectorPatches::view_projection_row * 16;

   // An upscaler is picked and hasn't failed (it then gives way to SMAA until picked again). Fixed for the whole frame (see
   // "OnPresent"): a selection made after the motion vector state was set would otherwise run the upscaler on mixed state.
   static bool IsSRActive(const DeviceData& device_data)
   {
      return GetGameDeviceData(device_data).sr_active;
   }

   // The main view's camera in vc4 (Mass Effect Legendary Edition's checks): not mirrored (a planar reflection's view projection has a
   // negative 3x3 determinant) and projecting (clip w depends on the position: a screen space draw has an identity one). Row vectors:
   // w is each row's 4th value.
   static bool IsMainViewCamera(const std::vector<uint8_t>& constants)
   {
      const Math::Matrix44D view_projection = SceneMotionVectors::ReadMatrix(constants, VIEW_PROJECTION_OFFSET);
      const double* const m = view_projection.GetData();
      const bool perspective = std::abs(m[3]) + std::abs(m[7]) + std::abs(m[11]) >= 0.5;
      return view_projection.Determinant() >= 0.f && perspective;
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
      static constexpr const char* log_tag = "Mass Effect 2";
      static constexpr MotionVectorPatch::Layout layout = MotionVectorPatches::layout;
      static constexpr auto cameras = MotionVectorPatches::cameras;
      static constexpr auto tie_break_rows = MotionVectorPatches::tie_break_rows;
      static constexpr auto frame_camera = MotionVectorPatches::frame_camera;
      static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)] = {"MV PS", "MV PS (mask)", "MV PS (mask)", "MV PS (blended)", "MV PS (blended, mask)", "MV PS (additive mask)", "", ""};
      static constexpr PixelShaderPatch blended_mask_patch = PixelShaderPatch::GAME_0;
      // ME2's additive translucents (holograms, the galaxy map, glows) blend ONE / ONE, not SRC_ALPHA / ONE as ME1's: without this
      // they'd write no mask. Its additive light passes blend ONE / ONE too, but test the stencil (EQUAL 0), which Core excludes.
      static constexpr PixelShaderPatch additive_one_mask_patch = PixelShaderPatch::GAME_1;

      // The fp16 scene, single sample, with a shader resource view (the fill and the upscaler read it). Filtered by the resource, not
      // the view (dgVoodoo binds single-slice array views).
      static bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& rtv_desc, const D3D11_TEXTURE2D_DESC& color_desc)
      {
         return rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && color_desc.ArraySize == 1 && color_desc.SampleDesc.Count == 1 && (color_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
      }

      static bool AcceptFrameCamera(const std::vector<uint8_t>& constants)
      {
         return IsMainViewCamera(constants);
      }

      // The upscalers that read the reactive mask the alpha blended draws write: FSR and Luma TAA (DLSS's current presets ignore it,
      // DLSS-Best-Practices TRN-2)
      static bool ReactiveMaskUsed(const DeviceData& device_data)
      {
         return g_sr_reactive_enable && IsSRActive(device_data) && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
      }

      // The unmatched alpha blended draws (particles: their vertices are rewritten every frame) have the camera motion only, not their
      // own: they also write the reactive mask
      static bool MaskUnmatchedBlended(DeviceData& device_data)
      {
         return ReactiveMaskUsed(device_data);
      }
      static bool CanFill(DeviceData& device_data)
      {
         return HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("ME2 Motion Vector Fill CS"));
      }

      // The marker texels' camera motion from the opaque scene's depth (the end of the scene fills the rest and the masks)
      static void FillMarkersBeforeBlend(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
      {
         FillMotionVectors(native_device, native_device_context, device_data, /* write_reactive */ false);
      }

      // A game pixel shader's "patch", from the bytecode its shader object was created with; empty with "error" if it can't be patched
      static std::vector<uint8_t> PatchPixelShader(PixelShaderPatch patch, const uint8_t* code, size_t code_size, std::string* error)
      {
         switch (patch)
         {
         case PixelShaderPatch::MOTION_VECTORS:
            return MotionVectorPatch::PatchPixelShader(code, code_size, MotionVectorPatches::layout, error, /* targets_only */ true);
         case PixelShaderPatch::MASK_ALPHA:
         case PixelShaderPatch::MASK_ADDITIVE:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, MotionVectorPatches::layout, MotionVectorPatches::reactive_slot,
               (patch == PixelShaderPatch::MASK_ADDITIVE ? MotionVectorPatch::ReactiveMode::ADDITIVE : MotionVectorPatch::ReactiveMode::ALPHA), error);
         case PixelShaderPatch::BLENDED:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, MotionVectorPatches::layout, UINT32_MAX, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         case blended_mask_patch:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, MotionVectorPatches::layout, MotionVectorPatches::reactive_slot, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         case additive_one_mask_patch:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, MotionVectorPatches::layout, MotionVectorPatches::reactive_slot, MotionVectorPatch::ReactiveMode::ADDITIVE_ONE, error);
         }
         return {};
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
      // A mirrored or non projecting view (see "IsMainViewCamera") doesn't open it. Before the vc4 buffer's first copied upload the view
      // is unknown and opens it (the frame's camera is still checked, "AcceptFrameCamera").
      if (ID3D11Buffer* const object_buffer = gd.mv.bound_states.ObjectBuffer(native_device_context))
      {
         constexpr size_t view_projection_end = VIEW_PROJECTION_OFFSET + SceneMotionVectors::CAMERA_SIZE;
         if (const auto* const latest = gd.mv.constants.Latest(gd.mv.constants.Register(object_buffer)); latest && latest->size() >= view_projection_end && !IsMainViewCamera(*latest))
            return;
      }
      // Halton (2, 3) over the upscaler's phase count. None until the upscaler is ready (the bridge's helper starting shows the scene as
      // it is, antialiased with SMAA). SR stays latched active until the next present after "None" is picked: no implementation then,
      // nor instance data.
      const SR::InstanceData* sr_instance_data = (IsSRActive(device_data) ? device_data.GetSRInstanceData() : nullptr);
      if (sr_instance_data && !sr_implementations[device_data.sr_type]->IsReady(sr_instance_data))
      {
         sr_instance_data = nullptr;
      }
      const bool sr_jitter = ((sr_instance_data && gd.mv_jitter_allowed) || g_mv_force_jitter) && !g_mv_disable_jitter;
      std::array<float, 2> jitter = (sr_jitter ? GetSRJitter(device_data, sr_instance_data) : std::array<float, 2>{});
#if ENABLE_SMAA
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
#else
      SceneMotionVectors::BeginFrame(&gd.mv, native_device, native_device_context, dsv, depth_size, jitter);
#endif
   }

   // A blend state writing RGB only, created on first use (null if it can't be)
   static ID3D11BlendState* GetRGBBlendState(ID3D11Device* native_device, MassEffect2GameDeviceData* gd)
   {
      if (!gd->rgb_blend_state)
      {
         D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
         blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
         native_device->CreateBlendState(&blend_desc, &gd->rgb_blend_state);
      }
      return gd->rgb_blend_state.get();
   }

   // DLAA, FSR 3 Native AA or Luma TAA on the jittered scene, its depth (from its alpha, see the fill) and the motion vectors; the result
   // goes back into the scene's color (or its copy, see "mv_scene_copy"), its alpha (the post passes' linear depth) kept. False if it
   // didn't draw (missing input, or the upscaler failed). "reactive_mask": the fill wrote this scene's masks.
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
      D3D11_TEXTURE2D_DESC scene_desc = {};
      scene->GetDesc(&scene_desc);
      SR::InstanceData* const sr_instance_data = device_data.GetSRInstanceData();
      if (!sr_instance_data)
         return false;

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
         if (SUCCEEDED(SRBridge::CreateSharableTexture(native_device, output_desc, &device_data.sr_output_color)))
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
      if (!GetRGBBlendState(native_device, &gd))
         return false;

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
      // last ones. A finite far (depth 1) even when the projection has none (FSR's context is FFX_FSR3_ENABLE_DEPTH_INFINITE only with
      // inverted depth).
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
      bool copy_only = false;
      if (gd.mv_scene_copy && !gd.mv_scene_read_by_end)
      {
         com_ptr<ID3D11Resource> copy_rtv_resource;
         if (gd.mv_scene_copy_rtv)
         {
            gd.mv_scene_copy_rtv->GetResource(&copy_rtv_resource);
         }
         if (copy_rtv_resource != gd.mv_scene_copy)
         {
            gd.mv_scene_copy_rtv.reset();
            com_ptr<ID3D11Texture2D> copy;
            if (SUCCEEDED(gd.mv_scene_copy->QueryInterface(&copy)))
            {
               D3D11_TEXTURE2D_DESC copy_desc = {};
               copy->GetDesc(&copy_desc);
               D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
               gd.mv.scene_rtv->GetDesc(&rtv_desc);
               if (copy_desc.BindFlags & D3D11_BIND_RENDER_TARGET)
               {
                  native_device->CreateRenderTargetView(copy.get(), &rtv_desc, &gd.mv_scene_copy_rtv);
               }
            }
         }
         copy_only = gd.mv_scene_copy_rtv != nullptr;
      }
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.rgb_blend_state.get(), nullptr, copy_vs, copy_ps,
         gd.sr_output_srv.get(), (copy_only ? gd.mv_scene_copy_rtv.get() : gd.mv.scene_rtv.get()), scene_desc.Width, scene_desc.Height);
      if (gd.mv_scene_copy && !copy_only)
      {
         native_device_context->CopyResource(gd.mv_scene_copy.get(), scene.get());
      }
      // Not while the bridge's helper starts (the color copied as it is): SMAA stays on and the next frame resets
      device_data.has_drawn_sr = sr_implementations[device_data.sr_type]->IsReady(sr_instance_data);
      return true;
   }

   // The depth and camera motion fill (see "Luma_ME2_MotionVectorFill.hlsl"), with the reactive masks if "write_reactive". The caller
   // caches and restores the state. False if it didn't run.
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_reactive)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("ME2 Motion Vector Fill CS"));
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
      ID3D11UnorderedAccessView* const uavs[5] = {gd.mv.uav.get(), gd.mv.device_depth_uav.get(), (write_reactive ? gd.mv.reactive_uav.get() : nullptr), (write_reactive ? gd.mv.transparency_uav.get() : nullptr),
         (write_reactive ? gd.mv.reactive_previous_uav.get() : nullptr)};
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

   // Ends the scene at its first post pass: the fill (the last camera motion, the depth, the reactive masks), then the upscaler, both
   // before that pass reads the scene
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
      const bool write_reactive = reactive && SceneMotionVectors::EnsureReactiveMasks(&gd.mv, native_device, native_device_context, output_size, /*previous*/ true);
      const bool filled = std::exchange(gd.mv.fill_pending, false) && FillMotionVectors(native_device, native_device_context, device_data, write_reactive);
      // The upscaler's depth comes from the fill
      if (IsSRActive(device_data) && filled)
      {
         [[maybe_unused]] const bool drawn = DrawUpscaler(native_device, native_device_context, device_data, write_reactive);
#if DEVELOPMENT
         gd.mv.stats.sr_draws += drawn;
#endif
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

public:
   // The motion vector events (Core's: the motion vector target in every blend state with dgVoodoo's impossible per-target blends
   // repaired, the tracked bindings and the vc4 copies)
   static void SetEvents(bool enable)
   {
      SceneMotionVectors::SetEvents<GetSceneMotionVectors>(enable);
   }

   void OnInit(bool async) override
   {
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{ "hide_ui",
         &g_hide_ui }});
      Mcp::RegisterToggles({{"mv_enable", &g_mv_enable}, {"mv_debug_view", &g_mv_debug_view}, {"mv_force_jitter", &g_mv_force_jitter}, {"mv_disable_jitter", &g_mv_disable_jitter},
         {"sr_reactive_enable", &g_sr_reactive_enable}, { "sr_reactive_debug_view",
            &g_sr_reactive_debug_view }});
      Mcp::RegisterValues({{"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("mv.velocity", mv.texture),
         MCP_GAME_TEXTURE("mv.depth", mv.device_depth),
         MCP_GAME_TEXTURE("sr.reactive", mv.reactive),
         MCP_GAME_TEXTURE("sr.transparency", mv.transparency),
         MCP_GAME_TEXTURE("sr.draws_mask", mv.reactive_target),
         MCP_GAME_TEXTURE("mv.scene_copy", mv_scene_copy),
         MCP_GAME_TEXTURE("mv.scene", mv.scene_color),
         MCP_GAME_TEXTURE("sr.output", sr_output_srv)});
      Mcp::RegisterShaderTags("scene_post", kScenePostHashes);
#if ENABLE_BLOOM
      Mcp::RegisterMirroredToggle("luma_bloom_enable", &g_luma_bloom_enable, &cb_luma_global_settings.GameSettings.LumaBloomEnable);
#endif
#if ENABLE_SMAA
      Mcp::RegisterToggles({{"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, { "smaa_predication",
                               &g_smaa_predication }});
      Mcp::RegisterValues({{"smaa_pred_tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f}, {"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.input", tex_input),
         MCP_GAME_TEXTURE("smaa.pred_mask", tex_pred),
         MCP_GAME_TEXTURE("smaa.output", tex_smaa_out),
         MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames.textures[0]),
         MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames.textures[1])});
#endif
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("scene.canvas", canvas_res), // The first four are released at every present
         MCP_GAME_TEXTURE("scene.uber_target", uber_rt_res),
         MCP_GAME_TEXTURE("scene.hdr", srv_scene),
         MCP_GAME_TEXTURE("bloom.mip0", srv_luma_bloom),
         MCP_GAME_TEXTURE("display_map.input", tex_display_map)});
      auto& gs = cb_luma_global_settings.GameSettings; // The settings sliders' ranges
      Mcp::RegisterValues({{"grade.exposure", &gs.Exposure, 0.f, 2.f}, {"grade.contrast", &gs.Contrast, 0.f, 2.f}, {"grade.saturation", &gs.Saturation, 0.f, 2.f},
         {"grade.highlights_desaturation", &gs.HighlightsDesaturation, 0.f, 1.f}, {"bloom.intensity", &gs.BloomIntensity, 0.f, 2.f}, {"bloom.threshold", &gs.BloomThreshold, 0.f, 4.f},
         {"video.auto_hdr_enable", &gs.VideoAutoHDREnable, 0.f, 1.f}, {"video.auto_hdr_boost", &gs.VideoAutoHDRBoost, 0.f, 1.f}, {"dithering", &gs.Dithering, 0.f, 1.f},
         {"vignette.intensity", &gs.VignetteIntensity, 0.f, 1.f}, {"film_grain.intensity", &gs.FilmGrainIntensity, 0.f, 1.f}});
      Mcp::RegisterShaderTags("uber_filmic", std::array{kUberPostFilmicHash, kUberPostFilmicHash_v281});
      Mcp::RegisterShaderTags("uber_hard_clip", std::array{kUberPostHash, kUberPostHash_v281});
      Mcp::RegisterShaderTags("material", std::array{kMaterialHash, kMaterialHash_v281, kMaterialGrainHash, kMaterialGrainHash_v281});
      Mcp::RegisterShaderTags("gamma", std::array{kGammaCorrectionHash, kGammaCorrectionHash_v281});
      Mcp::RegisterShaderTags("bloom_gather", std::array{kDofBloomGatherHash, kDofBloomGatherHash_v281, kDofBloomGather4Hash, kDofBloomGather4Hash_v281});
      // The UI_*.hlsl replacements, 2.87.x and 2.81.3
      Mcp::RegisterShaderTags("ui", std::array<uint32_t, 16>{0x33E6F2A1, 0x82409C2F, 0x1B3AC3BE, 0xC42B1F9B, 0x89A6B3EC, 0x8DA32F73, 0x2C849E5C, 0x7F95C9B7,
                                       0x33FB5223, 0x6DB9CD5A, 0x99A94FD5, 0x64C9AEC4, 0xD8C503D9, 0x7504EFB1, 0xDE418D30, 0x7B090F39});
      Mcp::RegisterShaderTags("video", std::array<uint32_t, 2>{0xE41621CF, 0x7EBF990A}); // Video_*.hlsl, 2.87.x and 2.81.3
#endif
      // "TONEMAP_TYPE" 1 (Luma) by default, as in the sibling ports; 0 is the vanilla reference HDR changes are
      // compared to.
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", /*default value*/ '1', true, false, /*tooltip*/ "0 - SDR: Vanilla (clamped reference)\n1 - HDR: extended native grade + MacLeod-Boynton hue emulation + C-infinity display map (SDR displays keep the vanilla grade)", /*max value*/ 1},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      sr_game_tooltip = "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n";

      // DLSS/FSR/Luma TAA: their depth and the camera motion from the scene's alpha, the CPU copies of vc4 (dgVoodoo maps it or
      // updates it), and the motion vector target in every blend state (see "SetEvents")
      native_shaders_definitions.emplace(CompileTimeStringHash("ME2 Motion Vector Fill CS"),
         ShaderDefinition("Luma_ME2_MotionVectorFill", reshade::api::pipeline_subobject_type::compute_shader));
      SetEvents(true);

#if ENABLE_SMAA
      // Core registers the 6 SMAA passes. Added here: the predication CS turning the scene's alpha (linear depth) into R16F
      // edge-ness in [0,1].
      native_shaders_definitions.emplace(CompileTimeStringHash("ME2 Depth Extract CS"),
         ShaderDefinition("Luma_ME2_DepthExtract", reshade::api::pipeline_subobject_type::compute_shader));
      // SMAA T2x's own passes ("SMAA_T2X" in Luma_SMAA_impl.hlsl). The edge detection and the vertex shaders are 1x's.
      native_shaders_definitions.emplace(CompileTimeStringHash("ME2 SMAA T2x Blending Weight Calculation PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = { {"SMAA_T2X", "1"} }});
      native_shaders_definitions.emplace(CompileTimeStringHash("ME2 SMAA T2x Neighborhood Blending PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = { {"SMAA_T2X", "1"} }});
      native_shaders_definitions.emplace(CompileTimeStringHash("ME2 SMAA T2x Resolve PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = { {"SMAA_T2X", "1"} }});
#endif
      native_shaders_definitions.emplace(CompileTimeStringHash("ME2 Display Map PS"),
         ShaderDefinition{"Luma_ME2_DisplayMap", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "display_map_ps"});

      // The canvas stores gamma so the game's UE3 Canvas HUD blends onto it as in vanilla; Core's display composition
      // decodes it and applies Game Paper White.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      // The game encodes with a plain power of [Engine.Client] DisplayGamma=2.2, which these match (ME1 shipped 1.6 and
      // uses the same pair).
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      // The HUD draws onto the same canvas after the material, so it needs its own UIPaperWhite and a gamma blend.
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // b12 and b13 are free: a capture of the uber draw shows the game binding only b0 to b5 (with Display Commander
      // loaded).
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // Defaults live in one place and are copied into the live cbuffer, so the reset buttons and the initial state
      // cannot drift apart. These have to be set: the cbuffer starts zeroed, and Exposure 0 is a black screen.
      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f; // Off: the reference's whitening is skipped, highlights keep their own purity
      default_luma_global_game_settings.Dithering = 1.f;
      default_luma_global_game_settings.VignetteIntensity = 1.f;
      default_luma_global_game_settings.FilmGrainIntensity = 1.f;
      // On with a modest boost: Bink bypasses the scene passes, so without it a cutscene sits flat at paper white. The boost
      // tops out at "VIDEO_AUTO_HDR_PEAK_NITS" (250): Bink is low-bitrate and a higher peak amplifies its block artifacts.
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      default_luma_global_game_settings.LumaBloomEnable = (ENABLE_BLOOM ? 1.f : 0.f);
      // 1.0 is exactly where the game's own bright-pass sits (both gather perms: any channel > 1.0).
      default_luma_global_game_settings.BloomThreshold = 1.f;
      // Until the gather's first readback: the engine drives this per zone over a ~5x range, and 1.0 is the highest value
      // logged.
      default_luma_global_game_settings.BloomScaleLive = 1.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;
   }

   void LoadConfigs() override
   {
      // "cb_luma_global_settings_dirty" is already true at init, so these reach the GPU on the first frame.
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VignetteIntensity", gs.VignetteIntensity);
      reshade::get_config_value(nullptr, NAME, "FilmGrainIntensity", gs.FilmGrainIntensity);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);

#if ENABLE_BLOOM
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", gs.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "LumaBloomEnable", g_luma_bloom_enable);
      gs.LumaBloomEnable = (g_luma_bloom_enable ? 1.f : 0.f); // mirror to both consumers (the uber and the gather)
#endif

#if ENABLE_SMAA
      // Plain globals rather than cbuffer fields: these drive the mod's own injected passes, not a shader setting.
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
#endif
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
#if ENABLE_SMAA
      ImGui::SeparatorText("Anti-Aliasing");
      const bool sr_active = IsSRActive(device_data);
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: shown off, the saved choice is kept
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Adds SMAA anti-aliasing (the game has none of its own; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable || sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_active);
      ImGui::EndDisabled();
      if (g_smaa_enable || sr_active)
      {
         DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      }
#endif // ENABLE_SMAA

      // --- Grade (read in Luma_ME2_Tonemap.hlsl; HDR display path only except Exposure, Dithering and the Effects) ---
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;
      ImGui::SeparatorText("Grade");

      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f, "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");

#if ENABLE_BLOOM
      ImGui::SeparatorText("Bloom");
      if (DrawSettingCheckbox("Luma Bloom Enable", "LumaBloomEnable", &g_luma_bloom_enable, true, "Replaces the game's bloom with a wider, softer HDR bloom."))
      {
         gs.LumaBloomEnable = (g_luma_bloom_enable ? 1.f : 0.f); // mirrored: the uber and the gather both read it
      }

      // Everything below drives the Luma pyramid and greys out with it: nothing here reaches the game's own glow.
      ImGui::BeginDisabled(!g_luma_bloom_enable);

      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &gs.BloomIntensity, gs_def.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");
      ImGui::EndDisabled();
#endif // ENABLE_BLOOM

      ImGui::SeparatorText("Effects");

      // MELE's Effects section is the twin. Both sliders scale only the effect, never the vignette's blue-tinted white
      // point, which is part of the vanilla grade.
      DrawSettingSlider("Vignette Intensity", "VignetteIntensity", &gs.VignetteIntensity, gs_def.VignetteIntensity, 0.f, 1.f, "Scales the game's vignette darkening (1 = vanilla, 0 = none).");
      DrawSettingSlider("Film Grain Intensity", "FilmGrainIntensity", &gs.FilmGrainIntensity, gs_def.FilmGrainIntensity, 0.f, 1.f, "Scales the game's film grain (1 = vanilla, 0 = off).");

      // Read in "Video_0xE41621CF_0x7EBF990A.ps_5_0.hlsl", gated on "TONEMAP_TYPE", not on the display mode
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &gs.VideoAutoHDREnable, gs_def.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");

      ImGui::BeginDisabled(gs.VideoAutoHDREnable <= 0.5f);
      DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &gs.VideoAutoHDRBoost, gs_def.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      ImGui::EndDisabled();

      DrawSettingCheckbox("Dithering", "Dithering", &gs.Dithering, gs_def.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      ImGui::Checkbox("Hide Gameplay UI", &g_hide_ui); // Session-only: a stuck "on" would look like a broken HUD
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("Disables the in-game UI.");

#if DEVELOPMENT
      ImGui::SeparatorText("Motion Vectors (DLSS/FSR)");
      ImGui::Checkbox("MV Enable", &g_mv_enable);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("Draws the scene with the motion vector shaders without an upscaler: camera and object motion (each draw finds its own\nprevious frame vc4). The image must not change; the debug view is black with a static camera and lights up only\nwhat moves. ReShade.log: patched/refused shaders. Not saved.");
      ImGui::Checkbox("MV Force Jitter", &g_mv_force_jitter);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("Jitters the scene (Halton 2/3, 8 phases) without an upscaler, with MV Enable. The image shakes by a subpixel; nothing\nmay flicker or lose pixels, and the debug view stays black with a static camera. Not saved.");
      ImGui::Checkbox("MV Disable Jitter", &g_mv_disable_jitter);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("No projection jitter under the upscaler (it gets zero jitter): isolates artifacts that come from the jitter. Not saved.");
      ImGui::Checkbox("FSR Reactive Mask", &g_sr_reactive_enable);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("Marks the pixels alpha blended draws drew, so FSR and Luma TAA trust their history less: the additive ones (glows,\nholograms) as reactive, the others (smoke, glass, water) as reactive over the threshold and as transparency & composition. Not saved.");
      ImGui::SliderFloat("FSR Reactive Scale", &g_sr_reactive_scale, 0.f, 4.f);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("The additive draws' reactivity, scaled, capped at 0.9.");
      ImGui::SliderFloat("FSR Reactive Threshold", &g_sr_reactive_threshold, 0.f, 1.f);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("The non-additive draws' alpha under it is 0, over it 0.9 (AMD's binary mask; AMD 0.2).");
      ImGui::Checkbox("FSR Reactive Debug View", &g_sr_reactive_debug_view);
      ImGui::Checkbox("MV Debug View", &g_mv_debug_view);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("Shows the motion vector target (absolute, in pixels) through Core's debug draw.");
#endif
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new MassEffect2GameDeviceData;
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      auto& gd = GetGameDeviceData(device_data);
      SceneMotionVectors::RegisterDevValues(gd.mv, &device_data);
      const auto& frame = gd.last_frame;
      Mcp::RegisterCounters({{"frame.uber_ran", &frame.uber_ran}, {"frame.uber_draws", &frame.uber_draws}, {"frame.uber_hash", &frame.uber_hash},
                               {"frame.canvas_finished", &frame.canvas_finished}, {"frame.display_mapped", &frame.display_mapped}, {"frame.gamma_ran", &frame.gamma_ran},
                               {"frame.smaa_width", &frame.smaa_width}, {"frame.smaa_height", &frame.smaa_height}, {"frame.sr_active", &frame.sr_active}, {"frame.t2x_active", &frame.t2x_active}, {"frame.t2x_phase", &frame.t2x_phase},
                               {"frame.mv_filled", &frame.mv_filled}, {"frame.mv_jitter_allowed", &frame.mv_jitter_allowed}, { "frame.has_drawn_sr",
                                  &frame.has_drawn_sr }},
         &device_data);
      // Live read-backs (writable for A/B, until the next readback lands): the gather's BloomScale, the upscalers' camera
      Mcp::RegisterDevValue({"bloom.scale_live", Mcp::DevValueKind::Float, &gd.bloom_scale_live, &device_data});
      Mcp::RegisterDevValue({"sr.vert_fov", Mcp::DevValueKind::Float, &gd.sr_vert_fov, &device_data});
      Mcp::RegisterDevValue({"sr.near_plane", Mcp::DevValueKind::Float, &gd.sr_near_plane, &device_data});
      Mcp::RegisterDevValue({"sr.far_plane", Mcp::DevValueKind::Float, &gd.sr_far_plane, &device_data});
#endif
   }

   void OnDestroyDeviceData(DeviceData& device_data) override
   {
#if DEVELOPMENT
      Mcp::Unregister(&device_data);
#endif
      Game::OnDestroyDeviceData(device_data);
   }

   // What already ran this frame, for the replacements whose input depends on it: the gather and FGammaCorrection read
   // "UberRanThisFrame", only FGammaCorrection reads "CanvasFinishedThisFrame".
   void UpdateLumaInstanceDataCB(CB::LumaInstanceDataPadded& data, CommandListData& cmd_list_data, DeviceData& device_data) override
   {
      const auto& game_device_data = GetGameDeviceData(device_data);
      data.GameData.UberRanThisFrame = game_device_data.has_drawn_uber ? 1.f : 0.f;
      data.GameData.CanvasFinishedThisFrame = game_device_data.has_finished_canvas ? 1.f : 0.f;
   }

#if ENABLE_SMAA
   // Whether "RunPostMaterialSMAA" has work: RCAS alone on a frame the upscaler antialiased, else SMAA
   static bool AntialiasesCanvas(const DeviceData& device_data)
   {
      return device_data.has_drawn_sr ? (g_rcas_sharpness > 0.f) : g_smaa_enable;
   }
   // SMAA on the finished gamma canvas, before the UE3 Canvas HUD draws onto it: after the material, the material-less
   // display map or the gamma pass. ME1's chain: snapshot (and predication mask) -> DrawSMAA (its blend filters the snapshot
   // in linear light, then the T2x resolve) -> [RCAS] -> canvas. On a frame the upscaler antialiased (ME1's and MoHA's
   // shape) only RCAS runs: snapshot -> RCAS -> canvas. No-op while anything is missing.
   void RunPostMaterialSMAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, MassEffect2GameDeviceData& gd, ID3D11Resource* canvas_res, ID3D11RenderTargetView* canvas_rtv)
   {
      if (!AntialiasesCanvas(device_data))
         return;
      uint4 cinfo{};
      DXGI_FORMAT cfmt = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(canvas_res, cinfo, cfmt);
      const uint32_t w = cinfo.x, h = cinfo.y;
      if (w == 0 || h == 0 || cfmt == DXGI_FORMAT_UNKNOWN)
         return;
      // Scratch takes the canvas' typed format: a typeless canvas (upgrades off) makes "CreateShaderResourceView(nullptr)"
      // fail and SMAA vanish silently. Same typeless family either way, so "CopyResource" stays legal.
      const DXGI_FORMAT scratch_fmt = (DXGI_FORMAT)reshade::api::format_to_default_typed((reshade::api::format)cfmt);

      // One resolution latch: every surface here is canvas-sized, so on a change drop the lot and let the per-pointer
      // checks rebuild. Core's SMAA intermediates follow the size themselves.
      if (gd.scratch_w != w || gd.scratch_h != h)
      {
         gd.ReleaseSMAAScratch();
         gd.scratch_w = w;
         gd.scratch_h = h;
      }

      if (!gd.tex_input)
      {
         // A clone of the canvas with the render target bind swapped for a shader resource one, since the chain writes the
         // canvas itself. Refreshed by a "CopyResource" every frame, hence no initial copy.
         gd.tex_input = CloneTexture<ID3D11Texture2D>(native_device, canvas_res, scratch_fmt,
            D3D11_BIND_SHADER_RESOURCE, D3D11_BIND_RENDER_TARGET, false, false)
                           .get();
         if (gd.tex_input)
         {
            native_device->CreateShaderResourceView(gd.tex_input.get(), nullptr, gd.srv_input.put());
         }
      }
      if (!gd.srv_input)
         return;

      if (device_data.has_drawn_sr)
      {
         if (!PrepareRCAS(native_device, device_data))
            return;
         native_device_context->CopyResource(gd.tex_input.get(), canvas_res);
         DrawRCAS(native_device_context, device_data, gd.srv_input.get(), canvas_rtv, g_rcas_sharpness);
         return;
      }
      gd.smaa_idle_frames = 0;

      // Shader-readiness gate (async loader / dev live-reload): skip SMAA this frame if anything is missing.
      if (!HasSMAAShaders(device_data))
         return;

      // Edge-ness from the scene alpha (linear depth). Scale and mask fall back together: 2.0 with a null mask would raise
      // the threshold frame-wide. The CS maps texels 1:1, hence the size check.
      auto* pred_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("ME2 Depth Extract CS"));
      bool pred_ok = g_smaa_predication && gd.srv_scene.get() != nullptr && pred_cs != nullptr;
      if (pred_ok)
      {
         uint4 sinfo{};
         DXGI_FORMAT sfmt = DXGI_FORMAT_UNKNOWN;
         GetResourceInfo(gd.srv_scene.get(), sinfo, sfmt);
         pred_ok = sinfo.x == w && sinfo.y == h;
      }
      if (pred_ok)
      {
         const float4 pred_constants = {g_smaa_pred_tolerance, 0.f, 0.f, 0.f};
         PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_pred), &pred_constants, sizeof(pred_constants));
         // Single channel with a UAV, so not a clone of the canvas.
         if (!gd.tex_pred)
         {
            const CD3D11_TEXTURE2D_DESC td(DXGI_FORMAT_R16_FLOAT, w, h, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
            if (SUCCEEDED(native_device->CreateTexture2D(&td, nullptr, gd.tex_pred.put())))
            {
               native_device->CreateUnorderedAccessView(gd.tex_pred.get(), nullptr, gd.uav_pred.put());
               native_device->CreateShaderResourceView(gd.tex_pred.get(), nullptr, gd.srv_pred.put());
            }
         }
         pred_ok = gd.cb_pred && gd.uav_pred && gd.srv_pred;
      }

      // RCAS decides the chain's shape (see "tex_smaa_out"), so resolve it before allocating.
      bool do_sharpen = g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data);
      if (do_sharpen)
      {
         if (!gd.tex_smaa_out)
         {
            // A clone of the canvas keeping its render target bind: SMAA writes here, RCAS reads it back. ".get()" because
            // "CloneTexture" returns ReShade's "com_ptr" while our members are Core's "ComPtr", which AddRefs on assignment.
            gd.tex_smaa_out = CloneTexture<ID3D11Texture2D>(native_device, canvas_res, scratch_fmt,
               D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 0, false, false)
                                 .get();
            if (gd.tex_smaa_out)
            {
               native_device->CreateRenderTargetView(gd.tex_smaa_out.get(), nullptr, gd.tex_smaa_out_rtv.put());
               native_device->CreateShaderResourceView(gd.tex_smaa_out.get(), nullptr, gd.tex_smaa_out_srv.put());
            }
         }
         if (!gd.tex_smaa_out_rtv || !gd.tex_smaa_out_srv)
            do_sharpen = false; // allocation failed: fall back to the un-sharpened chain rather than dropping SMAA
      }

      native_device_context->CopyResource(gd.tex_input.get(), canvas_res);

      // Scene alpha (linear depth) -> plane deviation edge-ness (R16F). Why an edge test rather than a rescale: see
      // "Luma_ME2_DepthExtract.hlsl".
      if (pred_ok)
      {
         DrawStateStack<DrawStateStackType::Compute> cs_state;
         cs_state.Cache(native_device_context, device_data.uav_max_count);
         ID3D11ShaderResourceView* ps_srv = gd.srv_scene.get();
         ID3D11UnorderedAccessView* ps_uav = gd.uav_pred.get();
         ID3D11Buffer* ps_cb = gd.cb_pred.get();
         // UAV first: an SRV set while its resource is still bound as a UAV is silently nulled
         native_device_context->CSSetUnorderedAccessViews(0, 1, &ps_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &ps_srv);
         native_device_context->CSSetConstantBuffers(0, 1, &ps_cb);
         native_device_context->CSSetShader(pred_cs, nullptr, 0);
         native_device_context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
         cs_state.Restore(native_device_context);
      }

      // SMAA T2x: SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the chain's
      // output (MoHA's). It needs this frame's motion vectors from the fill, at the canvas' size. Without them this frame is 1x and
      // the next one doesn't jitter.
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("ME2 SMAA T2x Blending Weight Calculation PS"));
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("ME2 SMAA T2x Neighborhood Blending PS"));
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("ME2 SMAA T2x Resolve PS"));
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      // The resolve writes RGB only: its frames hold the velocity length in alpha, the canvas keeps the snapshot's
      ID3D11BlendState* const rgb_blend_state = GetRGBBlendState(native_device, &gd);
      bool t2x = gd.t2x_active && gd.mv_filled && gd.mv.srv && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps && copy_vs && rgb_blend_state && GetViewTextureSize(gd.mv.srv.get()) == uint2{w, h};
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

      // Writing the canvas as the target is safe: the chain samples the snapshot, never the canvas itself.
      ID3D11RenderTargetView* const output_rtv = (do_sharpen ? gd.tex_smaa_out_rtv.get() : canvas_rtv);
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = gd.mv.srv.get()};
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames.rtvs[frame_index & 1].get() : output_rtv), gd.srv_input.get(), gd.srv_input.get(),
         (pred_ok ? gd.srv_pred.get() : nullptr) /*predication signal*/, nullptr /*metrics, bound above*/, (t2x ? &t2x_passes : nullptr));

      if (t2x)
      {
         gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, gd.mv.srv.get(), output_rtv, uint2{w, h}, rgb_blend_state, t2x_history, frame_index);
      }

      if (do_sharpen)
      {
         DrawRCAS(native_device_context, device_data, gd.tex_smaa_out_srv.get(), canvas_rtv, g_rcas_sharpness);
      }
   }
#endif // ENABLE_SMAA

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // Deferred contexts replay later, so a capture or an injected pass issued from one would land out of order (BL GOTY,
      // MEA and MoHA gate every hook the same way). Cached by Core, which avoids a per-draw virtual query.
      const bool is_immediate = cmd_list_data.is_primary;

      // DLAA/FSR/Luma TAA (ME1's hook): the scene's draws with motion vectors or jitter (see "DrawWithMotionVectors"), and the fill
      // and upscaler at its first post pass. Ahead of the hooks below, so the gather, uber, material and gamma all read the
      // upscaled scene.
      if (game_device_data.mv.active && is_immediate)
      {
         // A game draw (not Luma's) with a vertex shader, which the patched shaders can redo
         const bool game_mesh_draw = !is_custom_pass && original_draw_dispatch_func && *original_draw_dispatch_func && (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex;
         if (!game_device_data.mv.scene_done && std::ranges::any_of(kScenePostHashes, [&](uint32_t hash)
                                                   { return original_shader_hashes.Contains(hash, reshade::api::shader_stage::pixel); }))
         {
            if (game_device_data.mv.scene_open)
            {
#if DEVELOPMENT
               game_device_data.mv.stats.ended_by = uint32_t(original_shader_hashes.pixel_shaders[0]);
#endif
               // The scene or a copy of it (same description, CopyResource compatible) among the pass's textures
               game_device_data.mv_scene_copy.reset();
               game_device_data.mv_scene_read_by_end = false;
               if (game_device_data.mv.scene_color)
               {
                  com_ptr<ID3D11ShaderResourceView> srvs[8];
                  native_device_context->PSGetShaderResources(0, 8, &srvs[0]);
                  for (const auto& srv : srvs)
                  {
                     com_ptr<ID3D11Resource> resource;
                     if (srv)
                     {
                        srv->GetResource(&resource);
                     }
                     if (!resource || (resource != game_device_data.mv.scene_color && !AreResourcesEqual(resource.get(), game_device_data.mv.scene_color.get())))
                        continue;
                     if (resource == game_device_data.mv.scene_color)
                     {
                        game_device_data.mv_scene_read_by_end = true;
                     }
                     else if (!game_device_data.mv_scene_copy)
                     {
                        game_device_data.mv_scene_copy = resource;
                     }
                  }
               }
               EndScene(native_device, native_device_context, device_data);
            }
         }
         // Until the scene opens only the depth view matters
         else if (!game_device_data.mv.scene_done && !game_device_data.mv.scene_open && game_mesh_draw)
         {
            com_ptr<ID3D11DepthStencilView> scene_dsv;
            native_device_context->OMGetRenderTargets(0, nullptr, &scene_dsv);
            if (scene_dsv)
            {
               OpenScene(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0], scene_dsv.get());
            }
         }
         if (game_device_data.mv.scene_open && game_mesh_draw)
         {
            com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            com_ptr<ID3D11DepthStencilView> dsv;
            native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
            const bool motion_vectors = SceneMotionVectors::DrawWithMotionVectors<MotionVectorGame>(&game_device_data.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
            if (!motion_vectors)
            {
               SceneMotionVectors::UnbindBlendedTarget(&game_device_data.mv, native_device_context, rtvs, dsv.get());
            }
            const bool jitter = !motion_vectors && SceneMotionVectors::DrawWithJitter<MotionVectorGame>(&game_device_data.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
#if DEVELOPMENT
            Mcp::Annotate(cmd_list_data, motion_vectors ? "mv" : (jitter ? "jitter" : "unpatched"));
            if (const SceneMotionVectors::MotionVectorReject reject = std::exchange(game_device_data.mv.draw_reject, SceneMotionVectors::REJECT_COUNT); reject != SceneMotionVectors::REJECT_COUNT)
            {
               Mcp::Annotate(cmd_list_data, "mv_reject", int(reject));
            }
#endif
            if (motion_vectors || jitter)
               return DrawOrDispatchOverrideType::Replaced;
         }
      }
      // Every draw without a patched shader: the game's own, if the last patched draw's are still bound
      if (is_immediate)
      {
         PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv.bound_vertex_shader);
         PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv.bound_pixel_shader);
      }

      // Material-less frame (squad, galaxy map): the uber's canvas lacks the UI pre-scale and dither, so finish it as the
      // material would (pre-scale, dither, SMAA) before the first draw onto the uber's target, and hand it to Hide UI below
      // as this frame's canvas. An original PS hash (not UINT64_MAX) separates a game draw, replaced or not, from Luma's own.
      if (is_immediate && game_device_data.uber_rt_res && (!is_custom_pass || original_shader_hashes.pixel_shaders[0] != UINT64_MAX) && !IsMaterialPass(original_shader_hashes) && !IsGammaCorrectionPass(original_shader_hashes))
      {
         ComPtr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, rtv.put(), nullptr);
         ComPtr<ID3D11Resource> rt_res;
         if (rtv)
            rtv->GetResource(rt_res.put());
         if (rt_res && rt_res.get() == game_device_data.uber_rt_res.get())
         {
            // TONEMAP_TYPE 0 has no pre-scale or dither to add, so nothing to run (or allocate) there.
            auto* copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
            auto* map_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("ME2 Display Map PS"));
            if (GetShaderDefineCompiledNumericalValue(char_ptr_crc32("TONEMAP_TYPE")) >= 1 && copy_vs && map_ps)
            {
               uint4 info{};
               DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
               GetResourceInfo(rt_res.get(), info, fmt);
               const DXGI_FORMAT typed_fmt = (DXGI_FORMAT)reshade::api::format_to_default_typed((reshade::api::format)fmt);
               if (game_device_data.tex_display_map)
               {
                  uint4 sinfo{};
                  DXGI_FORMAT sfmt = DXGI_FORMAT_UNKNOWN;
                  GetResourceInfo(game_device_data.tex_display_map.get(), sinfo, sfmt);
                  if (sinfo.x != info.x || sinfo.y != info.y || sfmt != typed_fmt)
                  {
                     game_device_data.srv_display_map.reset();
                     game_device_data.tex_display_map.reset();
                  }
               }
               if (!game_device_data.tex_display_map)
               {
                  game_device_data.tex_display_map = CloneTexture<ID3D11Texture2D>(native_device, rt_res.get(), typed_fmt, D3D11_BIND_SHADER_RESOURCE, D3D11_BIND_RENDER_TARGET, false, false).get();
                  if (game_device_data.tex_display_map)
                     native_device->CreateShaderResourceView(game_device_data.tex_display_map.get(), nullptr, game_device_data.srv_display_map.put());
               }
               if (game_device_data.srv_display_map)
               {
                  native_device_context->CopyResource(game_device_data.tex_display_map.get(), rt_res.get());
                  SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
                  DrawStateStack<DrawStateStackType::FullGraphics> map_state;
                  map_state.Cache(native_device_context, device_data.uav_max_count);
                  DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, map_ps, game_device_data.srv_display_map.get(), rtv.get(), info.x, info.y, false);
                  map_state.Restore(native_device_context);
#if DEVELOPMENT
                  game_device_data.display_mapped_this_frame = true;
#endif
               }
            }
            ClaimFinishedCanvas(device_data, rtv.get());
#if ENABLE_SMAA
            RunPostMaterialSMAA(native_device, native_device_context, device_data, game_device_data, rt_res.get(), rtv.get());
#endif
         }
      }

      // Hide UI: cancel the draws into the canvas after it's finished. The render target test is required, since
      // "everything after" would also swallow the present blit.
      if (g_hide_ui && is_immediate && (!is_custom_pass || original_shader_hashes.pixel_shaders[0] != UINT64_MAX) && game_device_data.canvas_res && !IsGammaCorrectionPass(original_shader_hashes))
      {
         if (GetBoundRenderTargetResource(native_device_context).get() == game_device_data.canvas_res.get())
            return DrawOrDispatchOverrideType::Replaced;
      }

#if ENABLE_BLOOM
      // The gather runs before the uber: read its BloomScale here, deferred. Bloom-only, so it follows the bloom switch.
      // The once-per-frame ring check is in the gate (ME1's shape), so the gather's later draws in a frame skip the
      // constant buffer queries of "ReadCB4RowsDeferred".
      if (g_luma_bloom_enable && is_immediate && !game_device_data.bloom_cb_ring.advanced_this_frame && IsDofBloomGather(original_shader_hashes))
      {
         // The engine's BloomScale (cb4[11].x). Implausible data is rejected, keeping the last good value.
         float row[4];
         if (ReadCB4RowsDeferred(native_device, native_device_context, game_device_data.bloom_cb_ring, 11, 1, row) && row[0] >= 0.f && row[0] <= 4.f)
         {
            game_device_data.bloom_scale_live = row[0];
            game_device_data.bloom_scale_valid = true; // separate from the value: 0 is a legitimate reading (volume with bloom off)
         }
      }
#endif

#if DEVELOPMENT
      // Outside the once-a-frame latch below, so it counts every uber draw. The two permutations take different HDR
      // paths, so an A/B that changes nothing usually shows here.
      if (const uint32_t matched = is_immediate ? MatchedUberHash(original_shader_hashes) : 0; matched != 0)
      {
         game_device_data.uber_perm_hash = matched;
         game_device_data.uber_draws++;
      }
#endif

      if (is_immediate && !game_device_data.has_drawn_uber && IsUberPass(original_shader_hashes))
      {
         game_device_data.has_drawn_uber = true;
         game_device_data.ever_matched_keyed_pass = true;
         game_device_data.uber_rt_res = GetBoundRenderTargetResource(native_device_context);

         // Push LumaSettings at the seam, not inside a feature block: Core uploads only after this callback returns, so
         // every b13 consumer below would read last frame's buffer. Above the state stack; "updated_cbuffers" stays as is.
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);

#if ENABLE_SMAA || ENABLE_BLOOM
         // The scene at t0 (see "srv_scene"). Nothing overwrites it before the material draws. Not gated on
         // "is_custom_pass", which a replaced uber also sets.
         game_device_data.srv_scene.reset();
         native_device_context->PSGetShaderResources(0, 1, game_device_data.srv_scene.put());
#endif

#if ENABLE_BLOOM
         // Pre-glow by construction: the uber adds the halo later, in its own composite.
         BindLumaBloom(native_device, native_device_context, device_data, game_device_data.srv_scene.get());
#endif
      }
      // The material is the last scene pass, so it, not the uber, finishes the canvas on a normal frame.
      if (is_immediate && !game_device_data.has_finished_canvas && IsMaterialPass(original_shader_hashes))
      {
         game_device_data.ever_matched_keyed_pass = true;

         // The canvas SMAA antialiases and the present blit's source. Recaptured every frame, as an upgrade or resize can
         // swap the mirror; kept in device data for Hide UI's later draws.
         ComPtr<ID3D11RenderTargetView> canvas_rtv;
         native_device_context->OMGetRenderTargets(1, canvas_rtv.put(), nullptr);
         ClaimFinishedCanvas(device_data, canvas_rtv.get());

#if ENABLE_SMAA
         // Run the pass ourselves, then SMAA on the canvas, so the antialiasing lands before the HUD. Without the callback
         // Core issues the draw as usual, without AA. On a frame the upscaler already antialiased only RCAS runs.
         if (AntialiasesCanvas(device_data) && original_draw_dispatch_func != nullptr && canvas_rtv && game_device_data.canvas_res)
         {
            // Returning Replaced skips Core's cbuffer upload for this draw, and this replacement reads LumaSettings. Above
            // any state stack, since "Restore()" rolls the PS constant buffers back.
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);

            (*original_draw_dispatch_func)();
            RunPostMaterialSMAA(native_device, native_device_context, device_data, game_device_data, game_device_data.canvas_res.get(), canvas_rtv.get());
            return DrawOrDispatchOverrideType::Replaced; // we ran the original draw ourselves
         }
#endif
      }

      // UE3 FGammaCorrection (not seen drawing). Its replacement branches on what ran before it (see
      // "UpdateLumaInstanceDataCB"). On a frame with no finished canvas it finishes one itself, so the draw is issued from
      // here: LumaData is pushed before the latch flips (returning Replaced skips Core's upload), and the canvas is
      // captured for Hide UI and SMAA before the HUD. After a finished canvas it's left to Core, which uploads the
      // unchanged flags.
      if (is_immediate && IsGammaCorrectionPass(original_shader_hashes))
      {
         game_device_data.ever_matched_keyed_pass = true;
#if DEVELOPMENT
         game_device_data.gamma_drawn_this_frame = true;
#endif
         ComPtr<ID3D11RenderTargetView> canvas_rtv;
         native_device_context->OMGetRenderTargets(1, canvas_rtv.put(), nullptr);
         if (!game_device_data.has_finished_canvas && canvas_rtv && original_draw_dispatch_func != nullptr)
         {
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData);
            (*original_draw_dispatch_func)();

            ClaimFinishedCanvas(device_data, canvas_rtv.get());
#if ENABLE_SMAA
            RunPostMaterialSMAA(native_device, native_device_context, device_data, game_device_data, game_device_data.canvas_res.get(), canvas_rtv.get());
#endif
            return DrawOrDispatchOverrideType::Replaced;
         }
      }

      return DrawOrDispatchOverrideType::None;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);

      // One-shot wrong-wrapper warning (as ME1 and BL GOTY). A long budget: unlike ME1's, ME2's keyed passes don't draw
      // during the Bink boot logos (~15 s measured to the first material draw), so a short one would warn on a slow intro.
      constexpr uint32_t kBuildCheckFrames = 3600;
      if (game_device_data.frames_presented < kBuildCheckFrames && ++game_device_data.frames_presented == kBuildCheckFrames && !game_device_data.ever_matched_keyed_pass)
         reshade::log::message(reshade::log::level::warning,
            "[Luma] ME2: no keyed scene pass seen after warmup -- the dgVoodoo build is probably neither 2.87.3/2.87.5/2.87.6 nor 2.81.3, so every shader replacement is inactive (re-dump the shaders for it).");

#if DEVELOPMENT
      game_device_data.last_frame = {.uber_ran = game_device_data.has_drawn_uber,
         .uber_draws = game_device_data.uber_draws,
         .uber_hash = game_device_data.uber_perm_hash,
         .canvas_finished = game_device_data.has_finished_canvas,
         .display_mapped = game_device_data.display_mapped_this_frame,
         .gamma_ran = game_device_data.gamma_drawn_this_frame,
         .smaa_width = game_device_data.scratch_w,
         .smaa_height = game_device_data.scratch_h,
         .sr_active = game_device_data.sr_active,
         .t2x_active = game_device_data.t2x_active,
         .t2x_phase = uint32_t(game_device_data.t2x_phase + 1),
         .mv_filled = game_device_data.mv_filled,
         .mv_jitter_allowed = game_device_data.mv_jitter_allowed,
         .has_drawn_sr = device_data.has_drawn_sr.load()};
      game_device_data.uber_draws = 0;
      game_device_data.display_mapped_this_frame = false;
      game_device_data.gamma_drawn_this_frame = false;
#endif
      // DLSS/FSR/Luma TAA (ME1's): the history restarts after any frame it didn't draw (menus, loading, just picked); the selection
      // and the motion vector state are fixed here for the next frame (see "IsSRActive")
      game_device_data.mv_jitter_allowed = device_data.has_drawn_sr;
      game_device_data.sr_active = LatchSRFrame(device_data);
      game_device_data.mv_filled = false;
#if ENABLE_SMAA
      // SMAA T2x runs on the upscalers' motion vectors and gives way to an upscaler. Turned off, its frames go, and the motion vectors
      // go as when no upscaler is picked.
      game_device_data.t2x_phase = -1;
      const bool t2x_was_active = game_device_data.t2x_active;
      game_device_data.t2x_active = g_smaa_enable && g_smaa_t2x && !game_device_data.sr_active;
      if (t2x_was_active && !game_device_data.t2x_active)
      {
         game_device_data.t2x_frames.Release();
         device_data.release_sr_resources = true;
      }
      game_device_data.t2x_frames.ReleaseIfIdle(cb_luma_global_settings.FrameIndex, IDLE_RELEASE_FRAMES);
      const bool t2x_active = game_device_data.t2x_active;
#else
      constexpr bool t2x_active = false;
#endif
      // The uploads the buffer hooks missed while motion vectors were off make every earlier copy stale
      const bool mv_active = IsSRActive(device_data) || t2x_active || g_mv_enable;
      if (!game_device_data.mv.active.exchange(mv_active) && mv_active)
      {
         game_device_data.mv.constants.Restart();
      }
      // None picked: Core stopped the SR bridge's helper ("ReleaseResources"), our upscaler inputs and output go too. Recreated when
      // an upscaler is picked again (the helper takes seconds to start).
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false))
      {
         game_device_data.sr_output_srv.reset();
         if (!g_mv_enable && !t2x_active)
         {
            const std::unique_lock lock(game_device_data.mv.mutex);
            game_device_data.mv.ReleaseSceneResources();
            // The scene copy too (taken again at the next scene), so a resize after None doesn't keep the old one alive
            game_device_data.mv_scene_srv.reset();
            game_device_data.mv_scene_copy.reset();
            game_device_data.mv_scene_copy_rtv.reset();
         }
      }
      // The pooled vc4 copies only the pool holds are free for the next ones, as many as the last frame asked for; without motion
      // vectors, none
      game_device_data.mv.constants.TrimPool(game_device_data.mv.active);
#if DEVELOPMENT
      game_device_data.mv.stats.constants_pool = uint32_t(game_device_data.mv.constants.pool.size());
#endif
      // The reactive masks go once the fill stopped writing them (DLSS, the masks off, SMAA), like SMAA's resources
      if (game_device_data.mv.reactive_target && cb_luma_global_settings.FrameIndex - game_device_data.mv.sr_reactive_frame > IDLE_RELEASE_FRAMES)
      {
         const std::unique_lock lock(game_device_data.mv.mutex);
         game_device_data.mv.ReleaseReactiveMasks();
      }
      // A scene no post pass ended ends here: its jitter must not reach the next frame's draws before its first mesh
      game_device_data.mv.scene_open = false;
      game_device_data.mv.scene_done = false;
      game_device_data.mv.frame_ended = true;
      game_device_data.mv.fill_pending = false;
      // -1 at native resolution, 0 with XeSS once the upscaler draws (Core biases the anisotropic samplers, all of the game's with the
      // AF16x upgrade); none while the bridge's helper starts (SMAA on the unjittered scene)
      const float mip_lod_bias = ((IsSRActive(device_data) && game_device_data.mv_jitter_allowed) ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f);
      SetTextureMipLodBias(nullptr, device_data, mip_lod_bias);
#if DEVELOPMENT
      game_device_data.mv.last_stats = std::exchange(game_device_data.mv.stats, {});
      // "MV Debug View": Core's debug draw of the target, absolute values in pixels
      {
         const std::shared_lock lock(game_device_data.mv.mutex);
         if (g_mv_debug_view && game_device_data.mv.texture)
         {
            D3D11_TEXTURE2D_DESC desc = {};
            game_device_data.mv.texture->GetDesc(&desc);
            debug_draw_auto_clear_texture = false;
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace;
            device_data.debug_draw_texture = game_device_data.mv.texture.get();
            device_data.debug_draw_texture_format = desc.Format;
            device_data.debug_draw_texture_size = {desc.Width, desc.Height, 1, 1};
         }
         else if (g_sr_reactive_debug_view && game_device_data.mv.reactive)
         {
            debug_draw_auto_clear_texture = false;
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::RedOnly;
            debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
            device_data.debug_draw_texture = game_device_data.mv.reactive.get();
            device_data.debug_draw_texture_format = DXGI_FORMAT_R8_UNORM;
            device_data.debug_draw_texture_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y), 1, 1};
         }
         else if (device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == game_device_data.mv.texture.get() || device_data.debug_draw_texture.get() == game_device_data.mv.reactive.get()))
         {
            device_data.debug_draw_texture = nullptr;
         }
      }
#endif

      game_device_data.has_drawn_uber = false;
      game_device_data.has_finished_canvas = false;
      game_device_data.canvas_res.reset(); // do not hold a reference across frames: it would outlive a resize or a mirror swap
      game_device_data.uber_rt_res.reset();

#if ENABLE_SMAA || ENABLE_BLOOM
      // Recaptured every frame at the uber pass, never held across one
      game_device_data.srv_scene.reset();
#endif

#if ENABLE_BLOOM
      game_device_data.srv_luma_bloom.reset(); // Same rule: Core owns the pyramid, we only borrow mip 0 per frame
      game_device_data.bloom_cb_ring.advanced_this_frame = false;

      // The gather's BloomScale, the gain that makes Bloom Intensity 1 vanilla strength.
      if (game_device_data.bloom_scale_valid && std::abs(cb_luma_global_settings.GameSettings.BloomScaleLive - game_device_data.bloom_scale_live) > 1e-5f)
      {
         cb_luma_global_settings.GameSettings.BloomScaleLive = game_device_data.bloom_scale_live;
         device_data.cb_luma_global_settings_dirty = true;
      }

      // Give the memory back on the render thread: core's DrawKarisAverage output (~66 MB at 4K) and DrawBloom's mip chains
      // (~66 MB). Unconditional while off: resetting empty entries is a few lookups.
      if (!g_luma_bloom_enable)
      {
         ReleaseKarisAverage(device_data);
         ReleaseBloom();
      }
#endif

#if ENABLE_SMAA
      // Released here, not in the ImGui handler, so it happens on the render thread and never mid-frame (ME1's shape). Also once
      // SMAA stopped running (the upscaler antialiases every frame it draws). RCAS on the upscaler keeps the snapshot.
      const bool smaa_idle = !g_smaa_enable || ++game_device_data.smaa_idle_frames > IDLE_RELEASE_FRAMES;
      if (smaa_idle)
      {
         // Unconditional while idle, as the bloom's above
         if (IsSRActive(device_data) && g_rcas_sharpness > 0.f)
         {
            game_device_data.ReleasePredicationScratch();
            game_device_data.ReleaseSharpenScratch();
         }
         else if (game_device_data.tex_input)
         {
            game_device_data.ReleaseSMAAScratch();
            game_device_data.scratch_w = game_device_data.scratch_h = 0; // Core recreates lazily; keep the latch from claiming anything is current
         }
         ReleaseSMAAIntermediates(device_data);
      }
      else
      {
         if (!g_smaa_predication && game_device_data.tex_pred)
            game_device_data.ReleasePredicationScratch();
         if (g_rcas_sharpness <= 0.f && game_device_data.tex_smaa_out)
            game_device_data.ReleaseSharpenScratch();
      }
#endif
   }

   void PrintImGuiAbout() override
   {
      // Same text as the sibling dgVoodoo ports but for the game name. "ShellExecuteA" rather than "system()" (see the
      // includes).
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Mass Effect 2\" (2010) is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3 or XeSS native anti-aliasing or Luma TAA, HDR bloom and SMAA (with T2x), plus 16x anisotropic filtering.\n"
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
         ShellExecuteA(nullptr, "open", "https://ko-fi.com/dristoforcolumb", nullptr, nullptr, SW_SHOWNORMAL);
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
         ShellExecuteA(nullptr, "open", "https://github.com/Filoppi/Luma-Framework", nullptr, nullptr, SW_SHOWNORMAL);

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
      // The website has to be "", never nullptr: "SetGlobals" strncpy's it, and a null one crashes ucrtbase during DllMain,
      // which ReShade reports as addon load error 1114.
      Globals::SetGlobals(cleared_project_name, "Mass Effect 2 (2010) Luma mod", "", mod_version);

      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      // The in-game brightness slider is a D3D9 SetGammaRamp that dgVoodoo forwards to the OS device ramp, which would
      // distort the scRGB output. This only exposes Core's "Reset Gamma Ramp" button.
      allow_disabling_gamma_ramp = true;

      // Two clipping families, upgraded indirectly because changing a dgVoodoo resource's creation format black-screens the
      // game. Keyed by format, not hash; the size filters are load-bearing in a 32-bit process.
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      enable_indirect_texture_format_upgrades = true;
      enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectDependencies;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_typeless,     // the two full-res canvases: uber target and material target
         reshade::api::format::r16g16b16a16_typeless, // DoF/bloom gather, blur and blit targets, viewed as unorm
      };
      // "No1Px" is mandatory under dgVoodoo: it binds 1x1 placeholders in every unused sampler slot (all 32 in ME2's
      // captures), which pass the aspect filter, so Core would mirror those too.
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;

      // AF16x over the shipped MaxAnisotropy=4. "force_upgrade_linear_samplers" is load-bearing: mode 4 alone is a no-op
      // under dgVoodoo, which binds no anisotropic samplers. The LOD bias goes negative under an upscaler (see "OnPresent").
      enable_samplers_upgrade = true;
      samplers_upgrade_mode = 4;
      force_upgrade_linear_samplers = true;

#if !DEVELOPMENT
      // Folded into multi-hash files, or removed (DofBloomBlend)
      old_shader_file_names.emplace("Adrenaline_0x91D80151.ps_5_0.hlsl");
      old_shader_file_names.emplace("Adrenaline_0xFF3C26C8.ps_4_0.hlsl");
      old_shader_file_names.emplace("DofBloomBlend_0x780BCE69.ps_5_0.hlsl");
      old_shader_file_names.emplace("DofBloomBlend_0x8B012337.ps_4_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather4_0x3BEE36AD.ps_5_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather4_0xD4C3E9E1.ps_4_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather_0x565795ED.ps_5_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather_0xE5D70519.ps_4_0.hlsl");
      old_shader_file_names.emplace("Explosion_0x3FD68A66.ps_5_0.hlsl");
      old_shader_file_names.emplace("Explosion_0xA46F74FE.ps_4_0.hlsl");
      old_shader_file_names.emplace("FlameThrower_0x114001E9.ps_5_0.hlsl");
      old_shader_file_names.emplace("FlameThrower_0xC84D38B1.ps_4_0.hlsl");
      old_shader_file_names.emplace("FlashBang_0x163A77A8.ps_5_0.hlsl");
      old_shader_file_names.emplace("FlashBang_0x18ACC7C3.ps_4_0.hlsl");
      old_shader_file_names.emplace("GameOverBlood_0x1DCDB90F.ps_5_0.hlsl");
      old_shader_file_names.emplace("GameOverBlood_0x797EA2FC.ps_4_0.hlsl");
      old_shader_file_names.emplace("GammaCorrection_0x0160196C.ps_5_0.hlsl");
      old_shader_file_names.emplace("GammaCorrection_0x87D136D3.ps_4_0.hlsl");
      old_shader_file_names.emplace("HackMech_0x44ECBFE6.ps_4_0.hlsl");
      old_shader_file_names.emplace("HackMech_0x49020AEF.ps_5_0.hlsl");
      old_shader_file_names.emplace("HeatShimmer_0x00790ABF.ps_4_0.hlsl");
      old_shader_file_names.emplace("HeatShimmer_0xB1A6D54B.ps_5_0.hlsl");
      old_shader_file_names.emplace("Lift_0x82A6FB19.ps_5_0.hlsl");
      old_shader_file_names.emplace("Lift_0xD6DC25BB.ps_4_0.hlsl");
      old_shader_file_names.emplace("Lightning_0x1B75787A.ps_5_0.hlsl");
      old_shader_file_names.emplace("Lightning_0x91365A8E.ps_4_0.hlsl");
      old_shader_file_names.emplace("Material_0x277DA7AE.ps_5_0.hlsl");
      old_shader_file_names.emplace("Material_0xCF0CB35A.ps_5_0.hlsl");
      old_shader_file_names.emplace("Material_0xEA297C13.ps_4_0.hlsl");
      old_shader_file_names.emplace("Material_0xFEC7717C.ps_4_0.hlsl");
      old_shader_file_names.emplace("SecurityCam_0x4C05E62E.ps_5_0.hlsl");
      old_shader_file_names.emplace("SecurityCam_0xD58AF442.ps_4_0.hlsl");
      old_shader_file_names.emplace("Stunned_0x592A1E73.ps_5_0.hlsl");
      old_shader_file_names.emplace("Stunned_0x830682A5.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasSolidFade_0x33E6F2A1.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasSolidFade_0x82409C2F.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasSolid_0x1B3AC3BE.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasSolid_0xC42B1F9B.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasText_0x89A6B3EC.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasText_0x8DA32F73.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasTileTint_0x2C849E5C.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasTileTint_0x7F95C9B7.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasTile_0x33FB5223.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasTile_0x6DB9CD5A.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasTwoTexture_0x64C9AEC4.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_CanvasTwoTexture_0x99A94FD5.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_SolidFillAlpha_0x7504EFB1.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_SolidFillAlpha_0xD8C503D9.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_SolidFill_0x7B090F39.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_SolidFill_0xDE418D30.ps_5_0.hlsl");
      old_shader_file_names.emplace("UberPost_0x88CBF48C.ps_5_0.hlsl");
      old_shader_file_names.emplace("UberPost_0x9EE2F5B0.ps_4_0.hlsl");
      old_shader_file_names.emplace("UberPost_0xD95F610B.ps_4_0.hlsl");
      old_shader_file_names.emplace("UberPost_0xDB1022A7.ps_5_0.hlsl");
      old_shader_file_names.emplace("Video_0x7EBF990A.ps_4_0.hlsl");
      old_shader_file_names.emplace("Video_0xE41621CF.ps_5_0.hlsl");
#endif

      game = new MassEffect2Game();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      MassEffect2Game::SetEvents(false);
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   return TRUE;
}
