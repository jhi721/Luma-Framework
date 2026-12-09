// Mass Effect 3 (2012) Luma HDR mod: UE3, 32-bit, DX9 -> D3D11 via dgVoodoo2. 2.87.3 (2.87.5 and 2.87.6 emit the same)
// and 2.81.3 are keyed. The game has no depth SRV and no motion vectors of its own: the upscalers' are built by patched
// shaders (see "MotionVectorPatches.h"), as in ME1 and ME2.

// No auto-debugger MessageBox: it's invisible under borderless and blocks the loader (ReShade error 1114), as in ME1 and ME2.
#define DISABLE_AUTO_DEBUGGER 1

#define GAME_MASS_EFFECT_3 1

#define GEOMETRY_SHADER_SUPPORT 0
// Core's "SceneMotionVectors" patches shaders from their creation bytecode
#define LUMA_PATCH_BYTECODE_SYNC 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// A "Super Resolution" choice next to the SR bridge's DLSS, FSR and XeSS, drawn in process on any GPU
#define ENABLE_LUMA_TAA 1
// SMAA replaces the game's FXAA pass, or runs before the HUD on frames without it. Core auto-registers the 6 "SMAA ..." passes
// from "Luma_SMAA_impl.hlsl".
#define ENABLE_SMAA 1
#define ENABLE_RCAS 1
// SMAA's area texture without the U-shape smoothing (see "SMAA_AreaTex_SharpU.h")
#define SMAA_SMOOTH_U_SHAPES 0
// The Luma HDR bloom pyramid replaces the game's bloom. Core auto-registers the "Bloom ..." passes from "Luma_Bloom_impl.hlsl".
#define ENABLE_BLOOM 1
// The motion vector draws re-issue the game's: outside DEVELOPMENT only this define makes "original_draw_dispatch_func" non-null.
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1

#include "..\..\Core\core.hpp"
#include "MotionVectorPatches.h"
#include "..\..\Core\includes\patched_draws.h"

// The passes this mod acts on, keyed on the pixel shader
enum class Pass : uint8_t
{
   None,
   Uber,        // SFX uber post, any of its 64 cooked perms (see "kPasses")
   UberHalfRes, // motion blur into the half-res buffer
   Fxaa,        // FXAA 3 console (reads luma from the uber's alpha) or one of the PC presets FXAA0..5
   Video,       // Bink YCbCr to RGB, byte-identical to ME2 2010 and BL2/TPS
   // Vanilla bloom, quarter res (962x542 at 4K). Bright pass on both sources: tap * saturate((max(rgb) - cb4[8].y) * 0.5).
   DofBloomGather,  // full-res DoF perms: DoF blur + bloom in one target, x0.25
   BloomDownsample, // half-res perms: bloom only, /16, alpha 0
   BloomFilter,     // separable 14-tap blur (weights cb4[11..24]), H then V; also blurs the gather's DoF
   GammaCorrection, // UE3 FGammaCorrectionPixelShader, after a gamma-less uber
   PlainUber,       // the plain UE3 uber, not replaced (in-shader DoF; LOS/WAR/UIWorld chains)
   ScenePost,       // the other first post passes, which end the motion vector frame (see "IsScenePostPass")
};
static constexpr bool IsBloomSource(Pass pass)
{
   return pass == Pass::DofBloomGather || pass == Pass::BloomDownsample;
}

// Hashes per dgVoodoo build: 2.87.x emits ps_5_0, 2.81.3 ps_4_0, so every hash differs. The uber rows come from
// "_tools/dgv_hashgen" (every GlobalShaderCache perm run through each dgVoodoo build). Replacements bind by file name, the
// uber perms through the "UberPost" redirect in "DllMain".
struct PassHashes
{
   uint32_t hash;
   uint32_t hash_v281;
   Pass pass;
   const char* name;
};
static constexpr PassHashes kPasses[] = {
   {0x685A43D9, 0xB73CA1C8, Pass::Uber, "UberLUTGrainLinear"},
   {0xB43CE257, 0xF9AB584B, Pass::Uber, "UberLUTHalfResGrainLinear"},
   {0xFF1B76A7, 0x12995E01, Pass::Uber, "UberLUTGrain"},
   {0xAB8576E8, 0xBFB153C6, Pass::Uber, "UberLUTHalfResGrain"},
   {0x8304A8B9, 0x995D24D4, Pass::Uber, "UberALUGrainLinear"},
   {0x9A7A1687, 0x1B8A43A9, Pass::Uber, "UberALUHalfResGrainLinear"},
   {0x84B6C2C3, 0x29C0C474, Pass::Uber, "UberALUGrain"},
   {0x48C63FB7, 0x44984EF4, Pass::Uber, "UberALUHalfResGrain"},
   {0x2E0BF574, 0x4416D7E9, Pass::Uber, "UberLUTLinear"},
   {0xFFCB6EFA, 0xE95894AB, Pass::Uber, "UberLUTHalfResLinear"},
   {0xAE84C59B, 0xC4030C3C, Pass::Uber, "UberLUT"},
   {0xACAD5CA0, 0xB5904CD4, Pass::Uber, "UberLUTHalfRes"},
   {0x42E3BDCB, 0x9CF84701, Pass::Uber, "UberALULinear"},
   {0x712A322E, 0x41D9BBC6, Pass::Uber, "UberALUHalfResLinear"},
   {0x5C735D6E, 0x17BEB437, Pass::Uber, "UberALU"},
   {0xE7A392EB, 0xF1AF9739, Pass::Uber, "UberALUHalfRes"},
   {0x0D069CDE, 0xFE185DDC, Pass::Uber, "UberLUTGrainNoVignetteLinear"},
   {0x6B3E6DF1, 0x5D71BD7C, Pass::Uber, "UberLUTHalfResGrainNoVignetteLinear"},
   {0x7EC7DA77, 0xF1E2CDA3, Pass::Uber, "UberLUTGrainNoVignette"},
   {0x5F32C624, 0x264DE4D7, Pass::Uber, "UberLUTHalfResGrainNoVignette"},
   {0x832346E1, 0x3936DE2C, Pass::Uber, "UberALUGrainNoVignetteLinear"},
   {0xE7589782, 0x6620C17F, Pass::Uber, "UberALUHalfResGrainNoVignetteLinear"},
   {0x9908698D, 0xE2AE6960, Pass::Uber, "UberALUGrainNoVignette"},
   {0xF9781752, 0x7A179F9B, Pass::Uber, "UberALUHalfResGrainNoVignette"},
   {0x35B0E08F, 0x5ED815AB, Pass::Uber, "UberLUTNoVignetteLinear"},
   {0xFFBC0BFD, 0x689F70FE, Pass::Uber, "UberLUTHalfResNoVignetteLinear"},
   {0x58937398, 0x863033F5, Pass::Uber, "UberLUTNoVignette"},
   {0x8EEECCBA, 0xD2B23DBD, Pass::Uber, "UberLUTHalfResNoVignette"},
   {0xCCE7042E, 0xB10AB7CC, Pass::Uber, "UberALUNoVignetteLinear"},
   {0xCBFD8F26, 0x9E9D3D00, Pass::Uber, "UberALUHalfResNoVignetteLinear"},
   {0x891BC0A7, 0x1EDA93CD, Pass::Uber, "UberALUNoVignette"},
   {0xFC4F41E9, 0xED39AC42, Pass::Uber, "UberALUHalfResNoVignette"},
   {0xA3180A2B, 0x73643789, Pass::Uber, "UberLUTNoFilmicGrainLinear"},
   {0xC14D576C, 0xDE379AD8, Pass::Uber, "UberLUTNoFilmicHalfResGrainLinear"},
   {0x7042D182, 0x3C24AC91, Pass::Uber, "UberLUTNoFilmicGrain"},
   {0x534BD49E, 0xEF38D6F9, Pass::Uber, "UberLUTNoFilmicHalfResGrain"},
   {0x4F0A97F0, 0xD0D6DCA7, Pass::Uber, "UberALUNoFilmicGrainLinear"},
   {0xE528B090, 0x716BBC5B, Pass::Uber, "UberALUNoFilmicHalfResGrainLinear"},
   {0x5BDA3568, 0x9CD8E5C9, Pass::Uber, "UberALUNoFilmicGrain"},
   {0x641D856A, 0x4D0F74EB, Pass::Uber, "UberALUNoFilmicHalfResGrain"},
   {0x48521F78, 0xF3C9AF3D, Pass::Uber, "UberLUTNoFilmicLinear"},
   {0x88129E7A, 0xFFC3CC9C, Pass::Uber, "UberLUTNoFilmicHalfResLinear"},
   {0xF9DA1778, 0xF7B1BAAF, Pass::Uber, "UberLUTNoFilmic"},
   {0xFF453DE0, 0x326B5A4B, Pass::Uber, "UberLUTNoFilmicHalfRes"},
   {0xD9DFFCF0, 0xD94C250B, Pass::Uber, "UberALUNoFilmicLinear"},
   {0x1FB52803, 0x3C46729F, Pass::Uber, "UberALUNoFilmicHalfResLinear"},
   {0x854C2156, 0xCA998A2E, Pass::Uber, "UberALUNoFilmic"},
   {0x6AA620CC, 0x0F65A786, Pass::Uber, "UberALUNoFilmicHalfRes"},
   {0x32F54ADD, 0x02CA1467, Pass::Uber, "UberLUTNoFilmicGrainNoVignetteLinear"},
   {0x5EB80ADB, 0x57DB96AF, Pass::Uber, "UberLUTNoFilmicHalfResGrainNoVignetteLinear"},
   {0xC28D9EB7, 0xAAA786F0, Pass::Uber, "UberLUTNoFilmicGrainNoVignette"},
   {0x8992691B, 0xBD23672B, Pass::Uber, "UberLUTNoFilmicHalfResGrainNoVignette"},
   {0x263DF1A4, 0xD3867479, Pass::Uber, "UberALUNoFilmicGrainNoVignetteLinear"},
   {0x6E16F780, 0xE448D8FE, Pass::Uber, "UberALUNoFilmicHalfResGrainNoVignetteLinear"},
   {0xC3C57DAE, 0x1596394C, Pass::Uber, "UberALUNoFilmicGrainNoVignette"},
   {0x3660392B, 0xEF1DB99D, Pass::Uber, "UberALUNoFilmicHalfResGrainNoVignette"},
   {0x9422EDD7, 0xAD7310EA, Pass::Uber, "UberLUTNoFilmicNoVignetteLinear"},
   {0xBE74FC64, 0x3FE52182, Pass::Uber, "UberLUTNoFilmicHalfResNoVignetteLinear"},
   {0x81307299, 0x4F3A79EA, Pass::Uber, "UberLUTNoFilmicNoVignette"},
   {0x3317A943, 0x8032AAE8, Pass::Uber, "UberLUTNoFilmicHalfResNoVignette"},
   {0x1D058044, 0x7CC4991E, Pass::Uber, "UberALUNoFilmicNoVignetteLinear"},
   {0xDD4B7CA8, 0xDB7D3959, Pass::Uber, "UberALUNoFilmicHalfResNoVignetteLinear"},
   {0x2C967E0F, 0x64D47B6F, Pass::Uber, "UberALUNoFilmicNoVignette"},
   {0x556A0DAC, 0x2737F8FB, Pass::Uber, "UberALUNoFilmicHalfResNoVignette"},
   {0x21D4387A, 0xC3686CF1, Pass::UberHalfRes, "UberHalfRes"},
   {0x243EAC75, 0x5507643B, Pass::Fxaa, "FXAA"},
   {0xA34DF8D3, 0x77869865, Pass::Fxaa, "FXAA0"},
   {0x9B4A78AC, 0xE23621B7, Pass::Fxaa, "FXAA1"},
   {0x21EF8426, 0x24D2B985, Pass::Fxaa, "FXAA2"},
   {0x6CAE3E4B, 0xD71C06F6, Pass::Fxaa, "FXAA3"},
   {0xE17F7245, 0x291994CC, Pass::Fxaa, "FXAA4"},
   {0xAB1A7309, 0x6738B3A1, Pass::Fxaa, "FXAA5"},
   {0xE41621CF, 0x7EBF990A, Pass::Video, "Bink Video"},
   {0x699E0C60, 0xE39C6616, Pass::DofBloomGather, "DoF+Bloom Gather"},
   {0xA8595DEF, 0x4812865E, Pass::DofBloomGather, "DoF+Bloom Gather 4-tap"},
   {0xC6215545, 0xF9A88A20, Pass::BloomDownsample, "Bloom Downsample"},
   {0x367ADFAB, 0x8B19200F, Pass::BloomFilter, "Bloom Filter"},
   {0x4F17DDD4, 0x016C392F, Pass::GammaCorrection, "Gamma Correction"},
   {0x1438F2FD, 0x999403BE, Pass::ScenePost, "DoF Gather"},
   {0xA0AFF33E, 0xE0BF75E7, Pass::ScenePost, "DoF Gather (Motion Blur)"},
   {0x17C2C64B, 0xDF606B84, Pass::ScenePost, "Motion Blur Downsample"},
   {0xB818B50E, 0x26D3A8EF, Pass::ScenePost, "DoF Downsample"},
   {0x287DC488, 0x11FA1765, Pass::PlainUber, "UE3 Uber Post"},
   {0xEE5B9D5F, 0x272FC7F0, Pass::PlainUber, "UE3 Uber Post 2"},
};
static const PassHashes* FindPass(uint32_t ps_hash)
{
   for (const auto& entry : kPasses)
   {
      if (entry.hash == ps_hash || entry.hash_v281 == ps_hash)
         return &entry;
   }
   return nullptr;
}

// Both builds' hashes of every "kPasses" entry of these passes
static std::vector<uint32_t> GetPassHashes(std::initializer_list<Pass> passes)
{
   std::vector<uint32_t> hashes;
   for (const auto& entry : kPasses)
   {
      if (std::ranges::find(passes, entry.pass) != passes.end())
      {
         hashes.push_back(entry.hash);
         hashes.push_back(entry.hash_v281);
      }
   }
   return hashes;
}

// The scene's first post passes, which end the motion vector frame (the upscaler runs right before them; NOTES.md "Post order"). The
// engine's scene copy (blit 0xD3E4E0BD) is a generic blit, so it's not one: the end pass' read of the copy is handled by "mv_scene_copy",
// which finds it among that pass' textures however it was written.
static constexpr std::initializer_list<Pass> kScenePostPasses = {Pass::Uber, Pass::PlainUber, Pass::UberHalfRes, Pass::DofBloomGather, Pass::BloomDownsample, Pass::GammaCorrection, Pass::ScenePost};
static constexpr bool IsScenePostPass(Pass pass)
{
   return std::ranges::contains(kScenePostPasses, pass);
}

// The "UI_*.hlsl" replacements (GFx), 2.87.x and 2.81.3. On a frame without FXAA (in-game AA off, menus) the anti-aliasing runs
// before the first of them after the uber.
static constexpr uint32_t kUIHashes[] = {0x7FF2B5B2, 0xDE05CA06, 0xD07946B8, 0x7005354E, 0x25583650, 0x48E816BD, 0x6C41344F, 0xB6B2877F, 0x9891F2E7, 0xCFC54BFC,
   0x00925546, 0xA944CF2C, 0xDE418D30, 0x7B090F39, 0x031A4E7D, 0xE503EDE8, 0x85FE6D6B, 0x522204BB, 0xB82943AC, 0x72E55794, 0xF6D31D83, 0xC39DDA45,
   0x7B7C3D6F, 0x9ACAA1F0, 0x8F31BF49, 0x725CF0EC, 0xBBE84E4C, 0x926407B3};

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
// "OnPresent"): ~10 s at 60 fps, so menus and loading screens between upscaled frames, which run SMAA, don't recreate them each time
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

static bool g_hide_ui = false; // session-only, never persisted

#if ENABLE_BLOOM
// Uber bindings of the Luma bloom ("Luma_ME3_Tonemap.hlsl"): clear of every perm's t0..t5 / s0..s5 and of dgVoodoo's b3/b4.
static constexpr uint32_t kLumaBloomSlot = 6;     // t6 = Core's "DrawBloom" mip 0, s6 = linear sampler
static constexpr uint32_t kBloomSourceCBSlot = 5; // b5 = GPU copy of this frame's gather/downsample b4 (bloom scale)
// Pyramid sigmas in mip texels (resolution-independent), ME1 2007's.
static constexpr float g_bloom_sigmas[] = {1.5f, 2.f, 2.f, 2.f, 1.f, 0.5f};
#endif

#if ENABLE_SMAA
// User settings, persisted in the mod's "NAME" config section (see "LoadConfigs").
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false; // SMAA T2x: a two phase jitter and the previous frame, through the upscalers' motion vectors
// RCAS on the SMAA or upscaler output, off (0) by default as in ME1, BL2 and TW2. At 0 its intermediate is never allocated.
static float g_rcas_sharpness = 0.f;
// Not persisted, live through the dev MCP only. Predication is a bisect switch: on geometry it relaxes the threshold back
// to base ULTRA, never below, so off is only worse. The tolerance is the plane deviation counted as a full edge, as a
// fraction of view depth.
static bool g_smaa_predication = true;
static float g_smaa_pred_tolerance = 0.02f;
#endif

struct MassEffect3GameDeviceData final : public GameDeviceData
{
   // Wrong-wrapper guard (ME1's shape). Every replacement is bound by shader hash, and the hashes are dgVoodoo's
   // output: any build other than 2.87.3/2.87.5/2.87.6 or 2.81.3 re-hashes all of them, so the whole mod goes silently
   // inactive (vanilla picture, dead sliders, not one error). Sticky across frames.
   bool ever_matched_keyed_pass = false;
   uint32_t frames_presented = 0; // counts up to the check frame, then stops
#if DEVELOPMENT
   // The last complete frame's state, the MCP's "frame.*" counters, taken at present before the per-frame resets.
   // "fxaa_ran" is the game's own FXAA (SMAA off or not ready), "smaa_ran" SMAA in its place.
   struct FrameSnapshot
   {
      uint32_t uber_draws = 0, uber_hash = 0;
      uint32_t fxaa_ran = 0, smaa_ran = 0, smaa_width = 0, smaa_height = 0;
      uint32_t bloom_drawn = 0;
      uint32_t sr_active = 0, t2x_active = 0, t2x_phase = 0, mv_filled = 0, mv_jitter_allowed = 0, has_drawn_sr = 0;
   };
   FrameSnapshot last_frame;
   // The uber permutation drawn last (survives a frame without one, such as a loading screen) and this frame's uber draw count
   uint32_t uber_perm_hash = 0;
   uint32_t uber_draws = 0;
   bool fxaa_ran_this_frame = false;
   bool smaa_ran_this_frame = false;
#endif

   // An uber drew this frame: the anti-aliasing of a frame without FXAA waits for it (see "RunCanvasAntiAliasing"). Reset every present.
   bool has_drawn_uber = false;

   // ---- DLAA / FSR 3 Native AA / Luma TAA with motion vectors and jitter from patched shaders (Core's "SceneMotionVectors", one
   // per-draw buffer: dgVoodoo's vc4; ME2's glue) ----
   // DLSS, FSR and XeSS run in the x64 helper of Core's SR bridge (the game is 32-bit, see "SRBridge.h"), Luma TAA in process.
   // Backs "IsSRActive", latched at present: Core's "Super Resolution" selection can change after it, mid frame for the draws.
   bool sr_active = false;
   // RGB only writes (see "GetRGBBlendState"): the upscaler's output and SMAA T2x's resolve keep their target's alpha
   com_ptr<ID3D11BlendState> rgb_blend_state;
   // The upscaler's output, drawn from this view into the scene and its copy (see "DrawUpscaler"). Their alpha (1 - device depth,
   // which the post passes read) is kept.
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
   // The copy of the scene the first post pass reads (UE3 resolves the scene surface into a texture, here with the blit 0xD3E4E0BD),
   // null if it reads none. The upscaler's output goes into the scene and the copy (see "DrawUpscaler").
   com_ptr<ID3D11Resource> mv_scene_copy;
   com_ptr<ID3D11RenderTargetView> mv_scene_copy_rtv;
   // The open scene's view (see "IsNewView"): its PreViewTranslation (the camera position, only from a vertex shader reading it: the
   // others hold an older one), near plane and view projection determinant (field of view). None until a draw's vc4 shows it.
   struct ViewSignature
   {
      std::optional<std::array<float, 3>> pre_view_translation;
      double near_plane = 0.0;
      double determinant = 0.0;
   };
   std::optional<ViewSignature> scene_view;
#if ENABLE_SMAA
   // SMAA T2x (see "RunSMAA"), set at present for the whole frame like "sr_active". The scene jitters only after a frame the resolve
   // ran. The phase is chosen when the scene opens, -1 if it didn't jitter.
   bool t2x_active = false;
   int t2x_phase = -1;
   SMAAT2xFrames t2x_frames;
#endif

   // The uber's fp16 scene (device Z in alpha), captured at its draw: the Luma bloom's source and SMAA predication's.
   // Reset every present.
   ComPtr<ID3D11ShaderResourceView> srv_scene;
   // The final canvas, FXAA's render target or, without FXAA, the first UI draw's after the uber: everything drawn to it after
   // the anti-aliasing is the UI (Hide Gameplay UI).
   // Reset every present, so a resize or a mirror swap never outlives a frame.
   ComPtr<ID3D11Resource> canvas_res;

#if ENABLE_BLOOM
   // GPU copy of this frame's bloom source b4 (gather or downsample), bound to the uber at b5 for its row 8.x, the
   // engine's per-volume bloom scale: same-frame, no CPU readback. If it wasn't copied this frame, b5 is null and there's no bloom.
   ComPtr<ID3D11Buffer> cb_bloom_source_copy;
   bool bloom_source_copied = false;
   bool bloom_drawn_this_frame = false;
   // Core's "DrawBloom" mip 0, owned by Core (this is an AddRef'd view). Rebuilt every frame.
   ComPtr<ID3D11ShaderResourceView> srv_luma_bloom;
#endif

#if ENABLE_SMAA
   // Captured at the uber draw for SMAA predication: a GPU copy of the uber's own b4, whose MinZ_MaxZRatio row the
   // depth-extract CS needs to decode srv_scene's Z.
   ComPtr<ID3D11Buffer> cb_uber_copy;
   bool uber_constants_copied = false;

   // SMAA (ME1 2007's shape, see "RunSMAA")
   // Canvas size every resource below (and Core's "DrawSMAA" intermediates) was created for. A change releases them all.
   uint32_t smaa_w = 0, smaa_h = 0;
   uint32_t smaa_idle_frames = 0; // Presents since SMAA last ran
   // Metrics CB (b1, "CB::SmaaMetrics"), written every SMAA frame (T2x's phase changes per frame).
   com_ptr<ID3D11Buffer> cb_smaa_metrics;
   // Predication: srv_scene's depth turned into an edge-ness mask by the depth-extract CS.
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

   // RCAS. The intermediate exists only while sharpening is on: at 0 the last SMAA pass writes the canvas directly.
   ComPtr<ID3D11Texture2D> tex_smaa_out;
   ComPtr<ID3D11RenderTargetView> tex_smaa_out_rtv;
   ComPtr<ID3D11ShaderResourceView> tex_smaa_out_srv;

   void ReleaseSharpenScratch()
   {
      tex_smaa_out_rtv.reset();
      tex_smaa_out_srv.reset();
      tex_smaa_out.reset();
   }

   // Snapshot of the canvas for the anti-aliasing in place, on frames without FXAA (see "RunCanvasAntiAliasing"): the chain writes
   // the canvas, so it reads this copy. Sized by its own check, so the resolution latch of "RunSMAA" never releases it mid-chain.
   ComPtr<ID3D11Texture2D> tex_input;
   ComPtr<ID3D11ShaderResourceView> srv_input;

   void ReleaseCanvasSnapshot()
   {
      srv_input.reset();
      tex_input.reset();
   }

   // Turning the feature off gives the address space back (32-bit process).
   void ReleaseSMAAScratch()
   {
      ReleasePredicationScratch();
      ReleaseSharpenScratch();
   }
#endif
};

class MassEffect3Game final : public Game
{
   static MassEffect3GameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<MassEffect3GameDeviceData*>(device_data.game);
   }
   static const MassEffect3GameDeviceData& GetGameDeviceData(const DeviceData& device_data)
   {
      return *static_cast<const MassEffect3GameDeviceData*>(device_data.game);
   }

   // GPU copy of the bound PS b4 (dgVoodoo's constant mirror) into a private cbuffer, recreated on a size change: the
   // pass's constants for a later pass of the same frame, no stall.
   static bool CopyBoundPSConstants(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ComPtr<ID3D11Buffer>* copy)
   {
      ComPtr<ID3D11Buffer> cb;
      native_device_context->PSGetConstantBuffers(4, 1, cb.put());
      if (!cb)
         return false;
      D3D11_BUFFER_DESC bd = {};
      cb->GetDesc(&bd);
      D3D11_BUFFER_DESC copy_bd = {};
      if (*copy)
         (*copy)->GetDesc(&copy_bd);
      if (!*copy || copy_bd.ByteWidth != bd.ByteWidth)
      {
         copy->reset();
         copy_bd = {};
         copy_bd.ByteWidth = bd.ByteWidth;
         copy_bd.Usage = D3D11_USAGE_DEFAULT;
         copy_bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
         if (FAILED(native_device->CreateBuffer(&copy_bd, nullptr, copy->put())))
            return false;
      }
      native_device_context->CopyResource(copy->get(), cb.get());
      return true;
   }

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

   // The view of the bound vc4's latest upload (see "IsNewView"), none for a mirrored or non projecting one ("IsMainViewCamera") or before
   // the buffer's first copied upload
   static std::optional<MassEffect3GameDeviceData::ViewSignature> ReadViewSignature(ID3D11DeviceContext* native_device_context, SceneMotionVectors::State* mv, bool reads_pre_view_translation)
   {
      ID3D11Buffer* const object_buffer = mv->bound_states.ObjectBuffer(native_device_context);
      if (!object_buffer)
         return std::nullopt;
      const auto* const constants = mv->constants.Latest(mv->constants.Register(object_buffer));
      constexpr size_t view_projection_end = VIEW_PROJECTION_OFFSET + SceneMotionVectors::CAMERA_SIZE;
      if (!constants || constants->size() < view_projection_end || !IsMainViewCamera(*constants))
         return std::nullopt;
      MassEffect3GameDeviceData::ViewSignature view = {
         .near_plane = SR::GetViewProjectionCamera(reinterpret_cast<const float*>(constants->data() + VIEW_PROJECTION_OFFSET), /* row_vectors */ true).near_plane,
         .determinant = SceneMotionVectors::ReadMatrix(*constants, VIEW_PROJECTION_OFFSET).Determinant(),
      };
      constexpr size_t translation_offset = MotionVectorPatches::pre_view_translation_row * 16;
      if (reads_pre_view_translation && constants->size() >= translation_offset + 3 * sizeof(float))
      {
         std::array<float, 3> translation;
         std::memcpy(translation.data(), constants->data() + translation_offset, sizeof(translation));
         view.pre_view_translation = translation;
      }
      return view;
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
      static constexpr const char* log_tag = "Mass Effect 3";
      static constexpr MotionVectorPatch::Layout layout = MotionVectorPatches::layout;
      static constexpr auto cameras = MotionVectorPatches::cameras;
      static constexpr auto tie_break_rows = MotionVectorPatches::tie_break_rows;
      static constexpr auto frame_camera = MotionVectorPatches::frame_camera;
      static constexpr uint32_t pre_view_translation_row = MotionVectorPatches::pre_view_translation_row;
      static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)] = {"MV PS", "MV PS (mask)", "MV PS (mask)", "MV PS (blended)", "MV PS (blended, mask)", "MV PS (additive mask)", "", ""};
      static constexpr PixelShaderPatch blended_mask_patch = PixelShaderPatch::GAME_0;
      // UE3 2012's additive translucents blend ONE / ONE as ME2's, not SRC_ALPHA / ONE as ME1's: without this they'd write no mask. Its
      // light passes blend ONE / ONE too, but test the stencil (EQUAL 0, e.g. 0x0A48F892, 0x9D1586AC), which Core excludes.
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
         return HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("ME3 Motion Vector Fill CS"));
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

   // A later view than the open scene's, drawn with the frame camera's kind (Mass Effect Legendary Edition's "IsNewView"): a scene
   // capture draws into the scene's targets before the main view, the last one before post (NOTES.md "Views"). The same view is within
   // the noise of its passes' re-uploads: its position to a unit, near plane and determinant to 1 %.
   static bool IsNewView(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash)
   {
      auto& gd = GetGameDeviceData(device_data);
      const auto& vertex_shader = SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash);
      if (!vertex_shader.shader || !vertex_shader.frame_camera)
         return false;
      const std::optional<MassEffect3GameDeviceData::ViewSignature> view = ReadViewSignature(native_device_context, &gd.mv, vertex_shader.reads_pre_view_translation);
      if (!view)
         return false;
      // The scene opened at a draw without a known view: the first one after it is the scene's
      if (!gd.scene_view)
      {
         gd.scene_view = view;
         return false;
      }
      auto& scene_view = *gd.scene_view;
      bool same_view = std::abs(view->near_plane - scene_view.near_plane) <= 0.01 * std::abs(scene_view.near_plane) &&
                       std::abs(view->determinant - scene_view.determinant) <= 0.01 * std::abs(scene_view.determinant);
      if (view->pre_view_translation && scene_view.pre_view_translation)
      {
         for (size_t i = 0; i < 3; i++)
         {
            same_view &= std::abs((*view->pre_view_translation)[i] - (*scene_view.pre_view_translation)[i]) <= 1.f;
         }
      }
      if (same_view)
      {
         if (!scene_view.pre_view_translation)
         {
            scene_view.pre_view_translation = view->pre_view_translation;
         }
         return false;
      }
      // Only a view into output sized depth replaces the scene's (one into its own targets never reaches the screen through it)
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(0, nullptr, &dsv);
      const uint2 depth_size = (dsv ? GetViewTextureSize(dsv.get()) : uint2{});
      return depth_size.x == uint32_t(device_data.output_resolution.x) && depth_size.y == uint32_t(device_data.output_resolution.y);
   }

   // Opens the scene at the frame's first mesh draw into output sized depth, and again for a later view (see "IsNewView"): takes the
   // scene depth, rolls the last frame's camera and objects over and picks the jitter the whole scene draws with. Never after the
   // scene's end (the HUD and later passes).
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash, ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint2 depth_size = GetViewTextureSize(dsv);
      const auto& vertex_shader = SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash);
      if (depth_size.x != uint32_t(device_data.output_resolution.x) || depth_size.y != uint32_t(device_data.output_resolution.y) || !vertex_shader.shader)
         return;
      // A mirrored or non projecting view (see "IsMainViewCamera") doesn't open it. Before the vc4 buffer's first copied upload the view
      // is unknown and opens it (the frame's camera is still checked, "AcceptFrameCamera").
      if (ID3D11Buffer* const object_buffer = gd.mv.bound_states.ObjectBuffer(native_device_context))
      {
         constexpr size_t view_projection_end = VIEW_PROJECTION_OFFSET + SceneMotionVectors::CAMERA_SIZE;
         if (const auto* const latest = gd.mv.constants.Latest(gd.mv.constants.Register(object_buffer)); latest && latest->size() >= view_projection_end && !IsMainViewCamera(*latest))
            return;
      }
      gd.scene_view = (vertex_shader.frame_camera ? ReadViewSignature(native_device_context, &gd.mv, vertex_shader.reads_pre_view_translation) : std::nullopt);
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
   static ID3D11BlendState* GetRGBBlendState(ID3D11Device* native_device, MassEffect3GameDeviceData* gd)
   {
      if (!gd->rgb_blend_state)
      {
         D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
         blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
         native_device->CreateBlendState(&blend_desc, &gd->rgb_blend_state);
      }
      return gd->rgb_blend_state.get();
   }

   // DLAA, FSR 3 Native AA or Luma TAA on the jittered scene, its depth (from its alpha, see the fill) and the motion vectors. The result
   // goes into the scene's color and its copy ("mv_scene_copy"), keeping their alpha (1 - device depth, which the post passes read). False
   // if it didn't draw (missing input, or the upscaler failed). "reactive_mask": the fill wrote this scene's masks.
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

      EnsureSRTextures(native_device, &device_data, uint2{scene_desc.Width, scene_desc.Height}, std::addressof(gd.sr_output_srv));
      if (!device_data.sr_output_color || !gd.sr_output_srv)
      {
         // Back to SMAA until the upscaler is picked again
         device_data.sr_suppressed = true;
         return false;
      }
      if (!GetRGBBlendState(native_device, &gd))
         return false;

      // FSR needs the camera (vc4's view projection multiplies row vectors, translated world: no camera translation)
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
      // Always into the scene: the motion blur chain blits the scene into its copy again after the upscaler (0xD3E4E0BD after the
      // velocity pass), which would otherwise bring the jittered scene back. Into the copy too, through its own view when it can have one
      // (the RGB write mask keeps its alpha, the game's resolve of the same scene), else by copying the whole scene.
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.rgb_blend_state.get(), nullptr, copy_vs, copy_ps,
         gd.sr_output_srv.get(), gd.mv.scene_rtv.get(), scene_desc.Width, scene_desc.Height);
      if (gd.mv_scene_copy)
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
         if (gd.mv_scene_copy_rtv)
         {
            DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.rgb_blend_state.get(), nullptr, copy_vs, copy_ps,
               gd.sr_output_srv.get(), gd.mv_scene_copy_rtv.get(), scene_desc.Width, scene_desc.Height);
         }
         else
         {
            native_device_context->CopyResource(gd.mv_scene_copy.get(), scene.get());
         }
      }
      // Not while the bridge's helper starts (the color copied as it is): SMAA stays on and the next frame resets
      device_data.has_drawn_sr = sr_implementations[device_data.sr_type]->IsReady(sr_instance_data);
      return true;
   }

   // The depth and camera motion fill (see "Luma_ME3_MotionVectorFill.hlsl"), with the reactive masks if "write_reactive". The caller
   // caches and restores the state. False if it didn't run.
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_reactive)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("ME3 Motion Vector Fill CS"));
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
      // "depth_from_view" stays 0: the fill reads the device depth from the scene's alpha
      const CB::MotionVectorFillConstants constants = {
         .reprojection = gd.mv.reprojection,
         .jitter_ndc = {gd.mv.jitter_ndc[0], gd.mv.jitter_ndc[1]},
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

#if ENABLE_SMAA
   // Typed format: the canvases start as r8g8b8a8_typeless, and a typeless texture cannot back an SRV/RTV (ME2's fix).
   static bool CreateDefaultTex(ID3D11Device* device, uint32_t w, uint32_t h, UINT bind_flags, ComPtr<ID3D11Texture2D>* out, DXGI_FORMAT format)
   {
      out->reset();
      D3D11_TEXTURE2D_DESC td = {};
      td.Width = w;
      td.Height = h;
      td.MipLevels = 1;
      td.ArraySize = 1;
      td.Format = (DXGI_FORMAT)reshade::api::format_to_default_typed((reshade::api::format)format);
      td.SampleDesc.Count = 1;
      td.Usage = D3D11_USAGE_DEFAULT;
      td.BindFlags = bind_flags;
      return SUCCEEDED(device->CreateTexture2D(&td, nullptr, out->put()));
   }

   // SMAA (ME1 chain): gamma input (FXAA's t0, or the canvas' snapshot) -> [predication] -> DrawSMAA (its blend decodes the input
   // to linear itself, see "Luma_SMAA_impl.hlsl"; with T2x its resolve too) -> [RCAS] -> "canvas_rtv" (FXAA's render target, or the canvas itself). False when anything is not ready
   // (nothing drawn), so the caller lets the game's FXAA run instead.
   bool RunSMAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, MassEffect3GameDeviceData& gd, ID3D11ShaderResourceView* input_srv, ID3D11RenderTargetView* canvas_rtv)
   {
      uint4 cinfo{};
      DXGI_FORMAT cfmt = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(canvas_rtv, cinfo, cfmt);
      const uint32_t w = cinfo.x, h = cinfo.y;
      if (w == 0 || h == 0 || cfmt == DXGI_FORMAT_UNKNOWN)
         return false;

      // The shaders may not be compiled yet (async loading, or a live reload in development).
      if (!HasSMAAShaders(device_data))
         return false;

      // Resolution change: drop every size-bound resource of ours (DrawSMAA's intermediates follow the size themselves).
      if (gd.smaa_w != w || gd.smaa_h != h)
      {
         gd.ReleaseSMAAScratch();
         gd.smaa_w = w;
         gd.smaa_h = h;
      }

      // Scale and mask fall back together: 2.0 with a null mask would raise the threshold frame-wide. CS maps texels 1:1.
      auto* pred_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("ME3 Depth Extract CS"));
      bool pred_ok = g_smaa_predication && gd.srv_scene.get() != nullptr && gd.uber_constants_copied && pred_cs != nullptr;
      if (pred_ok)
      {
         uint4 sinfo{};
         DXGI_FORMAT sfmt = DXGI_FORMAT_UNKNOWN;
         GetResourceInfo(gd.srv_scene.get(), sinfo, sfmt);
         pred_ok = sinfo.x == w && sinfo.y == h;
      }
      if (pred_ok)
      {
         const float pred_constants[4] = {g_smaa_pred_tolerance, 0.f, 0.f, 0.f};
         const bool pred_constants_written = PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_pred), pred_constants, sizeof(pred_constants));
         if (!gd.uav_pred || !gd.srv_pred)
         {
            gd.ReleasePredicationScratch();
            if (CreateDefaultTex(native_device, w, h, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, std::addressof(gd.tex_pred), DXGI_FORMAT_R16_FLOAT))
            {
               native_device->CreateUnorderedAccessView(gd.tex_pred.get(), nullptr, gd.uav_pred.put());
               native_device->CreateShaderResourceView(gd.tex_pred.get(), nullptr, gd.srv_pred.put());
            }
         }
         pred_ok = pred_constants_written && gd.uav_pred && gd.srv_pred;
      }

      // SMAA T2x (ME2's): SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the
      // chain's output. It needs this frame's motion vectors from the fill, at the canvas' size. Without them this frame is 1x and
      // the next one doesn't jitter.
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("ME3 SMAA T2x Blending Weight Calculation PS"));
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("ME3 SMAA T2x Neighborhood Blending PS"));
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("ME3 SMAA T2x Resolve PS"));
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      // The resolve writes RGB only: its frames hold the velocity length in alpha, the target keeps its own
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
         return false;

      // RCAS decides the chain's shape: with sharpening off the last SMAA pass writes the canvas directly.
      bool do_sharpen = g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data);
      if (do_sharpen)
      {
         if (!gd.tex_smaa_out_rtv || !gd.tex_smaa_out_srv)
         {
            gd.ReleaseSharpenScratch();
            if (CreateDefaultTex(native_device, w, h, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, std::addressof(gd.tex_smaa_out), cfmt))
            {
               native_device->CreateRenderTargetView(gd.tex_smaa_out.get(), nullptr, gd.tex_smaa_out_rtv.put());
               native_device->CreateShaderResourceView(gd.tex_smaa_out.get(), nullptr, gd.tex_smaa_out_srv.put());
            }
         }
         if (!gd.tex_smaa_out_rtv || !gd.tex_smaa_out_srv)
            do_sharpen = false; // allocation failed: fall back to the un-sharpened chain rather than dropping SMAA
      }

      // The scene's device Z to view depth to plane-deviation edge-ness (R16F), see "Luma_ME3_DepthExtract.hlsl".
      if (pred_ok)
      {
         DrawStateStack<DrawStateStackType::Compute> pred_cs_state;
         pred_cs_state.Cache(native_device_context, device_data.uav_max_count);
         ID3D11ShaderResourceView* pred_srv = gd.srv_scene.get();
         ID3D11UnorderedAccessView* pred_uav = gd.uav_pred.get();
         ID3D11Buffer* pred_cbs[2] = {gd.cb_pred.get(), gd.cb_uber_copy.get()};
         native_device_context->CSSetShaderResources(0, 1, &pred_srv);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &pred_uav, nullptr);
         native_device_context->CSSetConstantBuffers(0, 2, pred_cbs);
         native_device_context->CSSetShader(pred_cs, nullptr, 0);
         native_device_context->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
         pred_cs_state.Restore(native_device_context);
      }

      // The game's next draw follows (the HUD, or FXAA's successor), and the T2x resolve and the metrics binding below don't restore
      // what they set
      DrawStateStack<DrawStateStackType::FullGraphics> smaa_state;
      smaa_state.Cache(native_device_context, device_data.uav_max_count);
      // Metrics at VS+PS b1, bound here rather than through "DrawSMAA()" (which restores the slot): the T2x resolve reads them too
      ID3D11Buffer* const metrics_cb = gd.cb_smaa_metrics.get();
      native_device_context->VSSetConstantBuffers(1, 1, &metrics_cb);
      native_device_context->PSSetConstantBuffers(1, 1, &metrics_cb);

      ID3D11RenderTargetView* const output_rtv = (do_sharpen ? gd.tex_smaa_out_rtv.get() : canvas_rtv);
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = gd.mv.srv.get()};
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames.rtvs[frame_index & 1].get() : output_rtv), input_srv, input_srv,
         (pred_ok ? gd.srv_pred.get() : nullptr) /*predication signal*/, nullptr /*metrics, bound above*/, (t2x ? &t2x_passes : nullptr));

      if (t2x)
      {
         gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, gd.mv.srv.get(), output_rtv, uint2{w, h}, rgb_blend_state, t2x_history, frame_index);
      }

      if (do_sharpen)
      {
         DrawRCAS(native_device_context, device_data, gd.tex_smaa_out_srv.get(), canvas_rtv, g_rcas_sharpness);
      }
      smaa_state.Restore(native_device_context);
      gd.smaa_idle_frames = 0;
      return true;
   }

   // A frame without FXAA (in-game AA off, menus): the uber writes the final canvas itself and the HUD follows on it, so the
   // anti-aliasing runs in place before the HUD's first draw, from a snapshot ("tex_input") as ME2's: SMAA (or T2x) and RCAS, or
   // RCAS alone on a frame the upscaler antialiased.
   void RunCanvasAntiAliasing(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, MassEffect3GameDeviceData& gd, ID3D11Resource* canvas_res, ID3D11RenderTargetView* canvas_rtv)
   {
      const bool anti_aliases = (device_data.has_drawn_sr ? (g_rcas_sharpness > 0.f) : g_smaa_enable);
      if (!anti_aliases)
         return;
      uint4 info{};
      DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(canvas_res, info, fmt);
      if (info.x == 0 || info.y == 0 || fmt == DXGI_FORMAT_UNKNOWN)
         return;
      // Typed: a typeless canvas would make "CreateShaderResourceView(nullptr)" fail. Same typeless family either way, so
      // "CopyResource" stays legal.
      const DXGI_FORMAT typed_fmt = (DXGI_FORMAT)reshade::api::format_to_default_typed((reshade::api::format)fmt);
      if (gd.tex_input)
      {
         uint4 snapshot_info{};
         DXGI_FORMAT snapshot_fmt = DXGI_FORMAT_UNKNOWN;
         GetResourceInfo(gd.tex_input.get(), snapshot_info, snapshot_fmt);
         if (snapshot_info.x != info.x || snapshot_info.y != info.y || snapshot_fmt != typed_fmt)
         {
            gd.ReleaseCanvasSnapshot();
         }
      }
      if (!gd.tex_input)
      {
         // A clone of the canvas with the render target bind swapped for a shader resource one. Refreshed by a "CopyResource" every
         // frame, hence no initial copy.
         gd.tex_input = CloneTexture<ID3D11Texture2D>(native_device, canvas_res, typed_fmt, D3D11_BIND_SHADER_RESOURCE, D3D11_BIND_RENDER_TARGET, false, false).get();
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
      native_device_context->CopyResource(gd.tex_input.get(), canvas_res);
      [[maybe_unused]] const bool smaa_ran = RunSMAA(native_device, native_device_context, device_data, gd, gd.srv_input.get(), canvas_rtv);
#if DEVELOPMENT
      gd.smaa_ran_this_frame = smaa_ran;
#endif
   }
#endif // ENABLE_SMAA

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
      Mcp::RegisterShaderTags("scene_post", GetPassHashes(kScenePostPasses));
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
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("scene.canvas", canvas_res), // Released at every present
         MCP_GAME_TEXTURE("scene.hdr", srv_scene)});
#if ENABLE_BLOOM
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("bloom.mip0", srv_luma_bloom)});
#endif
      // The settings sliders' ranges. "LumaBloomEnable" is the 0/1 float itself (no bool mirror here), like the video toggle.
      auto& gs = cb_luma_global_settings.GameSettings;
      Mcp::RegisterValues({{"grade.exposure", &gs.Exposure, 0.f, 2.f}, {"grade.contrast", &gs.Contrast, 0.f, 2.f}, {"grade.saturation", &gs.Saturation, 0.f, 2.f},
         {"grade.highlights_desaturation", &gs.HighlightsDesaturation, 0.f, 1.f}, {"luma_bloom_enable", &gs.LumaBloomEnable, 0.f, 1.f}, {"bloom.intensity", &gs.BloomIntensity, 0.f, 2.f},
         {"bloom.threshold", &gs.BloomThreshold, 0.f, 4.f}, {"video.auto_hdr_enable", &gs.VideoAutoHDREnable, 0.f, 1.f}, {"video.auto_hdr_boost", &gs.VideoAutoHDRBoost, 0.f, 1.f},
         {"dithering", &gs.Dithering, 0.f, 1.f}, {"vignette.intensity", &gs.VignetteIntensity, 0.f, 1.f}, {"film_grain.intensity", &gs.FilmGrainIntensity, 0.f, 1.f}});
      Mcp::RegisterShaderTags("uber", GetPassHashes({Pass::Uber}));
      Mcp::RegisterShaderTags("uber_half_res", GetPassHashes({Pass::UberHalfRes}));
      Mcp::RegisterShaderTags("fxaa", GetPassHashes({Pass::Fxaa}));
      Mcp::RegisterShaderTags("video", GetPassHashes({Pass::Video}));
      Mcp::RegisterShaderTags("bloom_gather", GetPassHashes({Pass::DofBloomGather, Pass::BloomDownsample}));
      Mcp::RegisterShaderTags("bloom_filter", GetPassHashes({Pass::BloomFilter}));
      Mcp::RegisterShaderTags("gamma", GetPassHashes({Pass::GammaCorrection}));
      Mcp::RegisterShaderTags("ui", kUIHashes);
#endif
      // "Luma_ME3_Tonemap.hlsl", shared by every uber perm replacement and the gamma correction.
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", /*default value*/ '1', true, false, /*tooltip*/ "0 - Vanilla SDR\n1 - Luma HDR (Vanilla+)", /*max value*/ 1},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      sr_game_tooltip = "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n";

      // DLSS/FSR/Luma TAA: their depth and the camera motion from the scene's alpha, the CPU copies of vc4 (dgVoodoo maps it or
      // updates it), and the motion vector target in every blend state (see "SetEvents")
      native_shaders_definitions.emplace(CompileTimeStringHash("ME3 Motion Vector Fill CS"),
         ShaderDefinition("Luma_ME3_MotionVectorFill", reshade::api::pipeline_subobject_type::compute_shader));
      SetEvents(true);

#if ENABLE_SMAA
      // Core auto-registers the 6 SMAA passes and RCAS (ENABLE_RCAS). Ours: the predication CS turning the scene's depth into R16F
      // edge-ness.
      native_shaders_definitions.emplace(CompileTimeStringHash("ME3 Depth Extract CS"),
         ShaderDefinition("Luma_ME3_DepthExtract", reshade::api::pipeline_subobject_type::compute_shader));
      // SMAA T2x's own passes ("SMAA_T2X" in "Luma_SMAA_impl.hlsl"). The edge detection and the vertex shaders are 1x's.
      native_shaders_definitions.emplace(CompileTimeStringHash("ME3 SMAA T2x Blending Weight Calculation PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = { {"SMAA_T2X", "1"} }});
      native_shaders_definitions.emplace(CompileTimeStringHash("ME3 SMAA T2x Neighborhood Blending PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = { {"SMAA_T2X", "1"} }});
      native_shaders_definitions.emplace(CompileTimeStringHash("ME3 SMAA T2x Resolve PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = { {"SMAA_T2X", "1"} }});
#endif

      // Same encoding as ME1/ME2: gamma canvas (FXAA and the gamma GFx HUD run on it after the uber), plain power 2.2
      // (the uber's output exponent, cb4[12].w or cb4[16].w on ALU perms). Core's composition decodes and applies UI
      // Paper White at present.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2'); // the uber pre-scales by Game/UI Paper White

      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // Manual paper-white sliders, not the OS reference level. Core gates the UI one on UI_DRAW_TYPE >= 1.
      use_os_reference_white_level = false;

      // Must be set: the cbuffer starts zeroed, and Exposure 0 is a black screen.
      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.VignetteIntensity = 1.f;
      default_luma_global_game_settings.FilmGrainIntensity = 1.f;
      default_luma_global_game_settings.Dithering = 1.f;
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      default_luma_global_game_settings.LumaBloomEnable = (ENABLE_BLOOM ? 1.f : 0.f);
      default_luma_global_game_settings.BloomThreshold = 1.f; // the game's bright-pass, cb4[8].y measured 1.0 everywhere
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;
   }

   void LoadConfigs() override
   {
      // cb_luma_global_settings_dirty is already true at init, so these reach the GPU on the first frame.
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "VignetteIntensity", gs.VignetteIntensity);
      reshade::get_config_value(nullptr, NAME, "FilmGrainIntensity", gs.FilmGrainIntensity);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
#if ENABLE_BLOOM
      reshade::get_config_value(nullptr, NAME, "LumaBloomEnable", gs.LumaBloomEnable);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", gs.BloomIntensity);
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
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;

#if ENABLE_SMAA
      ImGui::SeparatorText("Anti-Aliasing");
      const bool sr_active = IsSRActive(device_data);
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: shown off, the saved choice is kept
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Replaces the game's FXAA with SMAA (works with the game's Anti-Aliasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable || sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_active);
      ImGui::EndDisabled();
      if (g_smaa_enable || sr_active)
      {
         DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      }
#endif

      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f, "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");

#if ENABLE_BLOOM
      ImGui::SeparatorText("Bloom");
      // One switch for the uber, the replaced gathers and the Luma pyramid pass: it swaps the blooms.
      DrawSettingCheckbox("Luma Bloom Enable", "LumaBloomEnable", &gs.LumaBloomEnable, gs_def.LumaBloomEnable, "Replaces the game's bloom with a wider, softer HDR bloom.");

      // Everything below drives the Luma pyramid and greys out with it: nothing here reaches the game's own glow.
      ImGui::BeginDisabled(gs.LumaBloomEnable <= 0.5f);

      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &gs.BloomIntensity, gs_def.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");
      ImGui::EndDisabled();
#endif

      ImGui::SeparatorText("Effects");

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
      device_data.game = new MassEffect3GameDeviceData;
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      auto& gd = GetGameDeviceData(device_data);
      SceneMotionVectors::RegisterDevValues(gd.mv, &device_data);
      const auto& frame = gd.last_frame;
      Mcp::RegisterCounters({{"frame.uber_draws", &frame.uber_draws}, {"frame.uber_hash", &frame.uber_hash}, {"frame.fxaa_ran", &frame.fxaa_ran}, {"frame.smaa_ran", &frame.smaa_ran},
                               {"frame.smaa_width", &frame.smaa_width}, {"frame.smaa_height", &frame.smaa_height}, {"frame.bloom_drawn", &frame.bloom_drawn},
                               {"frame.sr_active", &frame.sr_active}, {"frame.t2x_active", &frame.t2x_active}, {"frame.t2x_phase", &frame.t2x_phase}, {"frame.mv_filled", &frame.mv_filled},
                               {"frame.mv_jitter_allowed", &frame.mv_jitter_allowed}, { "frame.has_drawn_sr",
                                  &frame.has_drawn_sr }},
         &device_data);
      // Live read-backs (writable for A/B, until the next frame's camera): the upscalers' camera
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

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      // Deferred contexts replay later, so anything read from or injected on one would be out of order. is_custom_pass is
      // also set on the game draws Luma replaced; only Luma's own passes have no original pixel shader.
      if (!cmd_list_data.is_primary || (is_custom_pass && original_shader_hashes.pixel_shaders[0] == SHADER_HASH_NONE))
         return DrawOrDispatchOverrideType::None;

      auto& game_device_data = GetGameDeviceData(device_data);
      const uint32_t ps_hash = original_shader_hashes.pixel_shaders[0] == SHADER_HASH_NONE ? 0u : (uint32_t)original_shader_hashes.pixel_shaders[0];
      const PassHashes* pass_entry = FindPass(ps_hash);
      const Pass pass = pass_entry ? pass_entry->pass : Pass::None;
      if (pass_entry)
      {
         game_device_data.ever_matched_keyed_pass = true;
      }

      // DLAA/FSR/Luma TAA (ME2's hook): the scene's draws with motion vectors or jitter (see "DrawWithMotionVectors"), and the fill
      // and upscaler at its first post pass. Ahead of the hooks below, so the gathers, the uber and FXAA all read the upscaled scene.
      if (game_device_data.mv.active)
      {
         // A game draw (not Luma's) with a vertex shader, which the patched shaders can redo
         const bool game_mesh_draw = !is_custom_pass && original_draw_dispatch_func && *original_draw_dispatch_func && (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex;
         // A scene capture's gamma correction into its own texture (256x256, before the main view, NOTES.md "Views") doesn't end the
         // scene: the main view reopens it (see "IsNewView")
         bool capture_resolve = false;
         if (pass == Pass::GammaCorrection)
         {
            com_ptr<ID3D11RenderTargetView> rtv;
            native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
            const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
            capture_resolve = rtv && GetViewTextureSize(rtv.get()) != output_size;
         }
         if (!game_device_data.mv.scene_done && IsScenePostPass(pass) && !capture_resolve)
         {
            if (game_device_data.mv.scene_open)
            {
#if DEVELOPMENT
               game_device_data.mv.stats.ended_by = uint32_t(original_shader_hashes.pixel_shaders[0]);
#endif
               // A copy of the scene (same description, CopyResource compatible) among the pass's textures
               game_device_data.mv_scene_copy.reset();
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
                     if (!resource || resource == game_device_data.mv.scene_color || !AreResourcesEqual(resource.get(), game_device_data.mv.scene_color.get()))
                        continue;
                     game_device_data.mv_scene_copy = resource;
                     break;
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
         // A later view drops the earlier one's camera, objects and motion vectors (a scene capture's), and the scene opens again for it.
         // If it can't, the next mesh draw tries.
         else if (game_device_data.mv.scene_open && game_mesh_draw && IsNewView(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]))
         {
            com_ptr<ID3D11DepthStencilView> scene_dsv;
            native_device_context->OMGetRenderTargets(0, nullptr, &scene_dsv);
            SceneMotionVectors::RestartView(&game_device_data.mv);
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
      PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv.bound_vertex_shader);
      PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv.bound_pixel_shader);

      // No FXAA this frame (in-game AA off, menus): the uber wrote the final canvas, which the HUD's first draw after it has bound.
      // It becomes this frame's canvas (Hide UI keys on it), and the anti-aliasing runs on it in place first. With FXAA, its hook
      // below claims the canvas before any HUD draw.
      if (game_device_data.has_drawn_uber && !game_device_data.canvas_res && std::ranges::contains(kUIHashes, ps_hash))
      {
         ComPtr<ID3D11RenderTargetView> canvas_rtv;
         native_device_context->OMGetRenderTargets(1, canvas_rtv.put(), nullptr);
         ComPtr<ID3D11Resource> canvas_res;
         if (canvas_rtv)
         {
            canvas_rtv->GetResource(canvas_res.put());
         }
         uint4 canvas_size{};
         DXGI_FORMAT canvas_format = DXGI_FORMAT_UNKNOWN;
         if (canvas_res)
         {
            GetResourceInfo(canvas_res.get(), canvas_size, canvas_format);
         }
         // A HUD draw into another target (a render to texture) isn't the canvas
         if (canvas_size.x == uint32_t(device_data.output_resolution.x) && canvas_size.y == uint32_t(device_data.output_resolution.y))
         {
            game_device_data.canvas_res = canvas_res;
            device_data.has_drawn_main_post_processing = true;
#if ENABLE_SMAA
            RunCanvasAntiAliasing(native_device, native_device_context, device_data, game_device_data, canvas_res.get(), canvas_rtv.get());
#endif
         }
      }

      // Hide Gameplay UI: cancel every game draw into the final canvas after FXAA wrote it, or after the anti-aliasing above ran in
      // place. Luma's own passes never reach here (gate above); replaced GFx draws do, and are cancelled.
      if (g_hide_ui && game_device_data.canvas_res)
      {
         ComPtr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, rtv.put(), nullptr);
         ComPtr<ID3D11Resource> rt;
         if (rtv)
            rtv->GetResource(rt.put());
         if (rt.get() == game_device_data.canvas_res.get())
            return DrawOrDispatchOverrideType::Replaced;
      }

#if ENABLE_BLOOM
      const bool luma_bloom = cb_luma_global_settings.GameSettings.LumaBloomEnable > 0.5f;
#endif
      // Either uber writes the scene's canvas: the HUD's first draw after it claims it on a frame without FXAA (see above)
      if (pass == Pass::Uber || pass == Pass::PlainUber)
      {
         game_device_data.has_drawn_uber = true;
      }
      if (pass == Pass::Uber)
      {
#if DEVELOPMENT
         game_device_data.uber_perm_hash = ps_hash;
         game_device_data.uber_draws++;
#endif
         game_device_data.srv_scene.reset();
         native_device_context->PSGetShaderResources(0, 1, game_device_data.srv_scene.put());

#if ENABLE_BLOOM
         // Pyramid off the fp16 linear scene at t0, pre-glow, once per frame (ME1 2007). Karis average first, so fireflies die
         // spatially (the game has no TAA). Core's draw helpers look their shaders up with "at()": run only once all compiled.
         if (luma_bloom && !game_device_data.bloom_drawn_this_frame && game_device_data.srv_scene && FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Bloom VS")) && FindShader(device_data.native_compute_shaders, CompileTimeStringHash("Karis Average CS")) && HasShaders(device_data.native_pixel_shaders, CompileTimeStringHash("Bloom Prefilter PS"), CompileTimeStringHash("Bloom Downsample PS"), CompileTimeStringHash("Bloom Upsample PS")))
         {
            game_device_data.bloom_drawn_this_frame = true;
            // The bloom passes read BloomThreshold from LumaSettings: push it at this seam (ME1), then cache it with the rest.
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
            DrawStateStack<DrawStateStackType::FullGraphics> bloom_state;
            bloom_state.Cache(native_device_context, device_data.uav_max_count);
            ComPtr<ID3D11ShaderResourceView> srv_karis;
            DrawKarisAverage(native_device, native_device_context, device_data, game_device_data.srv_scene.get(), srv_karis.put());
            // The sigmas are in mip texels, so nothing here is resolution-dependent.
            if (srv_karis)
               DrawBloom(native_device, native_device_context, device_data, srv_karis.get(), (int)std::size(g_bloom_sigmas), g_bloom_sigmas, game_device_data.srv_luma_bloom.put());
            bloom_state.Restore(native_device_context);
         }
         // Bound at every uber draw, nulls included: a stale slot samples garbage, a null one reads 0 (no bloom).
         ID3D11ShaderResourceView* bloom_srv = luma_bloom ? game_device_data.srv_luma_bloom.get() : nullptr;
         native_device_context->PSSetShaderResources(kLumaBloomSlot, 1, &bloom_srv);
         ID3D11SamplerState* bloom_sampler = device_data.sampler_state_linear.get();
         native_device_context->PSSetSamplers(kLumaBloomSlot, 1, &bloom_sampler);
         ID3D11Buffer* bloom_cb = game_device_data.bloom_source_copied ? game_device_data.cb_bloom_source_copy.get() : nullptr;
         native_device_context->PSSetConstantBuffers(kBloomSourceCBSlot, 1, &bloom_cb);
#endif

#if ENABLE_SMAA
         // Not on a frame the upscaler antialiased (it already drew, before the scene's post passes): SMAA doesn't run on it
         if (g_smaa_enable && g_smaa_predication && !device_data.has_drawn_sr)
         {
            game_device_data.uber_constants_copied = CopyBoundPSConstants(native_device, native_device_context, std::addressof(game_device_data.cb_uber_copy));
         }
#endif
      }

#if ENABLE_BLOOM
      // The bloom source runs before the uber: its constants carry the engine's per-volume bloom scale.
      if (luma_bloom && IsBloomSource(pass))
         game_device_data.bloom_source_copied = CopyBoundPSConstants(native_device, native_device_context, std::addressof(game_device_data.cb_bloom_source_copy));
#endif

      if (pass == Pass::Fxaa)
      {
         // FXAA writes the final canvas, the one the HUD draws on next: Hide Gameplay UI keys on it.
         ComPtr<ID3D11RenderTargetView> canvas_rtv;
         native_device_context->OMGetRenderTargets(1, canvas_rtv.put(), nullptr);
         game_device_data.canvas_res.reset();
         if (canvas_rtv)
            canvas_rtv->GetResource(game_device_data.canvas_res.put());
         // This draw is the frame's last scene pass (SMAA or FXAA): Core's per-frame flag, cleared at every present
         device_data.has_drawn_main_post_processing = true;
#if ENABLE_SMAA
         // FXAA reads the uber's canvas at t0 and writes the next canvas: the anti-aliasing takes both over and the FXAA draw is
         // skipped. Not ready or failed: the game's FXAA runs as usual.
         ComPtr<ID3D11ShaderResourceView> input_srv;
         native_device_context->PSGetShaderResources(0, 1, input_srv.put());
         if (input_srv && canvas_rtv)
         {
            if (device_data.has_drawn_sr)
            {
               // The upscaler antialiased this frame: FXAA never runs on its output, RCAS or a plain copy takes its place
               if (g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data))
               {
                  DrawRCAS(native_device_context, device_data, input_srv.get(), canvas_rtv.get(), g_rcas_sharpness);
                  return DrawOrDispatchOverrideType::Replaced;
               }
               auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
               auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
               if (copy_vs && copy_ps)
               {
                  uint4 canvas_size{};
                  DXGI_FORMAT canvas_format = DXGI_FORMAT_UNKNOWN;
                  GetResourceInfo(canvas_rtv.get(), canvas_size, canvas_format);
                  DrawStateStack<DrawStateStackType::FullGraphics> copy_state;
                  copy_state.Cache(native_device_context, device_data.uav_max_count);
                  DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, copy_ps,
                     input_srv.get(), canvas_rtv.get(), canvas_size.x, canvas_size.y, false);
                  copy_state.Restore(native_device_context);
                  return DrawOrDispatchOverrideType::Replaced;
               }
            }
            else if (g_smaa_enable && RunSMAA(native_device, native_device_context, device_data, game_device_data, input_srv.get(), canvas_rtv.get()))
            {
#if DEVELOPMENT
               game_device_data.smaa_ran_this_frame = true;
#endif
               return DrawOrDispatchOverrideType::Replaced;
            }
         }
#endif
#if DEVELOPMENT
         game_device_data.fxaa_ran_this_frame = true;
#endif
      }

      return DrawOrDispatchOverrideType::None;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);

      // One-shot wrong-wrapper warning (as ME1, ME2 and BL GOTY), with ME2's long budget (~60 s at 60 fps) so a slow boot
      // never warns. The Bink pass is keyed too, so the boot movies already count.
      constexpr uint32_t kBuildCheckFrames = 3600;
      if (game_device_data.frames_presented < kBuildCheckFrames && ++game_device_data.frames_presented == kBuildCheckFrames && !game_device_data.ever_matched_keyed_pass)
      {
         reshade::log::message(reshade::log::level::warning,
            "[Luma] ME3: no keyed scene pass seen after warmup -- the dgVoodoo build is probably neither 2.87.3/2.87.5/2.87.6 nor 2.81.3, so every shader replacement is inactive (re-dump the shaders for it).");
      }

#if DEVELOPMENT
      game_device_data.last_frame = {.uber_draws = game_device_data.uber_draws,
         .uber_hash = game_device_data.uber_perm_hash,
         .fxaa_ran = game_device_data.fxaa_ran_this_frame,
         .smaa_ran = game_device_data.smaa_ran_this_frame,
         .smaa_width = game_device_data.smaa_w,
         .smaa_height = game_device_data.smaa_h,
         .bloom_drawn = game_device_data.bloom_drawn_this_frame,
         .sr_active = game_device_data.sr_active,
         .t2x_active = game_device_data.t2x_active,
         .t2x_phase = uint32_t(game_device_data.t2x_phase + 1), // 0: no T2x, 1/2: its phases
         .mv_filled = game_device_data.mv_filled,
         .mv_jitter_allowed = game_device_data.mv_jitter_allowed,
         .has_drawn_sr = device_data.has_drawn_sr.load()};
      game_device_data.uber_draws = 0;
      game_device_data.fxaa_ran_this_frame = false;
      game_device_data.smaa_ran_this_frame = false;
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

      // Per-frame captures, and address space back when a feature is off. On the render thread, never mid-frame.
      game_device_data.has_drawn_uber = false;
      game_device_data.srv_scene.reset();
      game_device_data.canvas_res.reset();
#if ENABLE_BLOOM
      game_device_data.srv_luma_bloom.reset();
      game_device_data.bloom_source_copied = false;
      game_device_data.bloom_drawn_this_frame = false;
      // Give the memory back on the render thread: Core's "DrawKarisAverage" output (~66 MB at 4K) and "DrawBloom"'s mip chains
      // (~66 MB). Unconditional while off: resetting empty entries is a few lookups.
      if (cb_luma_global_settings.GameSettings.LumaBloomEnable <= 0.5f)
      {
         ReleaseKarisAverage(device_data);
         ReleaseBloom();
         game_device_data.cb_bloom_source_copy.reset();
      }
#endif
#if ENABLE_SMAA
      game_device_data.uber_constants_copied = false;
      // Also once SMAA stopped running (the upscaler antialiases every frame it draws, ME2's shape). RCAS on the upscaler keeps the
      // canvas snapshot it reads on frames without FXAA.
      const bool smaa_idle = !g_smaa_enable || ++game_device_data.smaa_idle_frames > IDLE_RELEASE_FRAMES;
      if (smaa_idle)
      {
         // Unconditional while idle, as the bloom's above
         game_device_data.ReleaseSMAAScratch();
         game_device_data.smaa_w = game_device_data.smaa_h = 0; // Core recreates its intermediates lazily, this keeps the size latch in sync
         if (!IsSRActive(device_data) || g_rcas_sharpness <= 0.f)
         {
            game_device_data.ReleaseCanvasSnapshot();
         }
         if (!g_smaa_enable)
         {
            game_device_data.cb_uber_copy.reset();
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
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Mass Effect 3\" (2012) is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, HDR bloom and SMAA (with T2x) in place of the game's FXAA, plus 16x anisotropic filtering.\n"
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
      // The website has to be "" and never nullptr: SetGlobals strncpy's it, and a null AVs in ucrtbase during
      // DllMain, which ReShade reports as addon load error 1114.
      Globals::SetGlobals(cleared_project_name, "Mass Effect 3 (2012) Luma mod", "", mod_version);

      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      // The in-game brightness slider is a D3D9 SetGammaRamp that dgVoodoo forwards to the OS device ramp, which
      // would distort the scRGB output. This only exposes Core's "Reset Gamma Ramp" button.
      allow_disabling_gamma_ramp = true;

      // Two HDR-clipping families, upgraded indirectly: changing a dgVoodoo resource's creation format black-screens the
      // game (ME1/ME2/MEA). Measured formats: the three 4K canvases (uber target, FXAA input, final canvas) are
      // r8g8b8a8_typeless, the DoF/bloom gather r16g16b16a16_typeless viewed unorm. The 4K 8-bit velocity buffer
      // has the canvases' description, so it gets a mirror too: harmless (its writers stay in the unit circle), and only
      // VRAM, as DEFAULT textures take no address space.
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      enable_indirect_texture_format_upgrades = true;
      enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectDependencies;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_typeless,
         reshade::api::format::r16g16b16a16_typeless,
      };
      // "No1Px" is mandatory under dgVoodoo: 1x1 placeholders fill every unused slot and pass the aspect filter.
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;

      // AF16x. force_upgrade_linear_samplers is load-bearing: dgVoodoo binds no ANISOTROPIC samplers, so mode 4 alone is
      // a no-op (ME1/ME2/TW2). The LOD bias goes negative under an upscaler (see "OnPresent").
      enable_samplers_upgrade = true;
      samplers_upgrade_mode = 4;
      force_upgrade_linear_samplers = true;

#if DEVELOPMENT
      for (const auto& entry : kPasses)
      {
         forced_shader_names.emplace(entry.hash, entry.name);
         forced_shader_names.emplace(entry.hash_v281, entry.name);
      }
#endif

      // The 64 uber perms share "UberPost_0x########.ps_5_0.hlsl": "kPasses" is the single source of their hash list, and
      // the shader's "#if _<HASH>" axes have to cover the same set
      for (const uint32_t hash : GetPassHashes({Pass::Uber}))
      {
         redirected_shader_hashes["UberPost"].insert(Shader::Hash_NumToStr(hash));
      }

#if !DEVELOPMENT
      // Single-hash files since folded into multi-hash ones, deleted from older installs: the uber perms', then the rest
      for (const auto& entry : kPasses)
      {
         if (entry.pass == Pass::Uber)
         {
            old_shader_file_names.emplace(std::format("{}_0x{:08X}.ps_5_0.hlsl", entry.name, entry.hash));
            old_shader_file_names.emplace(std::format("{}_0x{:08X}.ps_4_0.hlsl", entry.name, entry.hash_v281));
         }
      }
      old_shader_file_names.emplace("Adrenaline_0xC2ECE9BE.ps_5_0.hlsl");
      old_shader_file_names.emplace("Adrenaline_0xE8930280.ps_4_0.hlsl");
      old_shader_file_names.emplace("BansheeFlux_0x3D263E3B.ps_4_0.hlsl");
      old_shader_file_names.emplace("BansheeFlux_0xFD322D5D.ps_5_0.hlsl");
      old_shader_file_names.emplace("BioticCharge_0x9D80761E.ps_4_0.hlsl");
      old_shader_file_names.emplace("BioticCharge_0xA2719CC2.ps_5_0.hlsl");
      old_shader_file_names.emplace("BioticSmoke_0xBA93145A.ps_4_0.hlsl");
      old_shader_file_names.emplace("BioticSmoke_0xCC4C4307.ps_5_0.hlsl");
      old_shader_file_names.emplace("Devastator_0xC496AEC1.ps_4_0.hlsl");
      old_shader_file_names.emplace("Devastator_0xE67E8726.ps_5_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather4_0x4812865E.ps_4_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather4_0xA8595DEF.ps_5_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather_0x699E0C60.ps_5_0.hlsl");
      old_shader_file_names.emplace("DofBloomGather_0xE39C6616.ps_4_0.hlsl");
      old_shader_file_names.emplace("DroneElectric_0x3D185438.ps_5_0.hlsl");
      old_shader_file_names.emplace("DroneElectric_0xC8216DAC.ps_4_0.hlsl");
      old_shader_file_names.emplace("EMP_0x40AFEC6E.ps_4_0.hlsl");
      old_shader_file_names.emplace("EMP_0x7AFA2DEE.ps_5_0.hlsl");
      old_shader_file_names.emplace("FlameThrower_0x944C2DB7.ps_5_0.hlsl");
      old_shader_file_names.emplace("FlameThrower_0xDC95F35F.ps_4_0.hlsl");
      old_shader_file_names.emplace("GammaCorrection_0x016C392F.ps_4_0.hlsl");
      old_shader_file_names.emplace("GammaCorrection_0x4F17DDD4.ps_5_0.hlsl");
      old_shader_file_names.emplace("KroganBerserk_0xB61A439E.ps_4_0.hlsl");
      old_shader_file_names.emplace("KroganBerserk_0xDC69F039.ps_5_0.hlsl");
      old_shader_file_names.emplace("Marksman_0xBE2F59D3.ps_5_0.hlsl");
      old_shader_file_names.emplace("Marksman_0xCA67E9D2.ps_4_0.hlsl");
      old_shader_file_names.emplace("MotionBlurFB_0x1DB948AB.ps_5_0.hlsl");
      old_shader_file_names.emplace("MotionBlurFB_0xFDD95B40.ps_4_0.hlsl");
      old_shader_file_names.emplace("MotionBlurGreen_0x6E9A69A4.ps_4_0.hlsl");
      old_shader_file_names.emplace("MotionBlurGreen_0x7647C6CF.ps_5_0.hlsl");
      old_shader_file_names.emplace("MotionBlurGth002_0x4EAB245D.ps_5_0.hlsl");
      old_shader_file_names.emplace("MotionBlurGth002_0xFA8624D7.ps_4_0.hlsl");
      old_shader_file_names.emplace("SecurityVision_0x502629C0.ps_5_0.hlsl");
      old_shader_file_names.emplace("SecurityVision_0xCCEBE454.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolidAlphaMultiply_0xC39DDA45.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolidAlphaMultiply_0xF6D31D83.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolidAlpha_0x7005354E.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolidAlpha_0xD07946B8.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolidMultiply_0x72E55794.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolidMultiply_0xB82943AC.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolid_0x7FF2B5B2.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxSolid_0xDE05CA06.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextTextureSRGB_0x725CF0EC.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextTextureSRGB_0x8F31BF49.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxText_0x9891F2E7.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxText_0xCFC54BFC.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureMultiply_0x926407B3.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureMultiply_0xBBE84E4C.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureSRGBMultiply_0x7B7C3D6F.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureSRGBMultiply_0x9ACAA1F0.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureTintMultiply_0x522204BB.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureTintMultiply_0x85FE6D6B.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureTint_0x25583650.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTextureTint_0x48E816BD.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTexture_0x00925546.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTexture_0xA944CF2C.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTwoTextureMultiply_0x031A4E7D.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTwoTextureMultiply_0xE503EDE8.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTwoTexture_0x6C41344F.ps_5_0.hlsl");
      old_shader_file_names.emplace("UI_GFxTwoTexture_0xB6B2877F.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_SolidFill_0x7B090F39.ps_4_0.hlsl");
      old_shader_file_names.emplace("UI_SolidFill_0xDE418D30.ps_5_0.hlsl");
      old_shader_file_names.emplace("Video_0x7EBF990A.ps_4_0.hlsl");
      old_shader_file_names.emplace("Video_0xE41621CF.ps_5_0.hlsl");
#endif

      game = new MassEffect3Game();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      MassEffect3Game::SetEvents(false);
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   return TRUE;
}
