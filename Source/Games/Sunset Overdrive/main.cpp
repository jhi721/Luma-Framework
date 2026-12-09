#define GAME_SUNSET_OVERDRIVE 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 1
// DLSS, FSR, XeSS and Luma TAA run at native resolution on the pre-tonemap scene, in place of the game's SMAA (see "DrawSR")
#define ENABLE_LUMA_TAA 1
// The velocity passes (with the motion vector target added), the bloom's split bright passes (on the pre-SR scene) and
// "PS_OcclCoverDropouts" (the reactive mask's copy point) draw through "original_draw_dispatch_func"
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// Core's SMAA in place of the game's SMAA blend, 1x and T2x (see "DrawSMAAInPlaceOfBlend")
#define ENABLE_SMAA 1
#define ENABLE_RCAS 1
// Core's SMAA area texture without the U-shape smoothing (see "SMAA_AreaTex_SharpU.h")
#define SMAA_SMOOTH_U_SHAPES 0

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\patched_draws.h"

// Sunset Overdrive (PC, 2018) is an x64 D3D11 game on Insomniac's engine. Its engine shaders are embedded in "Sunset.exe" along with
// name tables, which the shader names below come from, and the post passes below were confirmed in game.
// The 16 "PS_ToneMap*" permutations (bloom, 3D LUT, film grain and vignette, each on or off) apply the exposure, a per-channel 1D tone
// curve, the bloom, the sRGB encoding and the LUT (see "Includes/ToneMap.hlsl").
const ShaderHashesList shader_hashes_ToneMap = {.pixel_shaders = {
                                                   0x92D51420,
                                                   0x7880CCF1,
                                                   0x86EE37B6,
                                                   0xC291251A,
                                                   0xE4EAD75E,
                                                   0x6619803F,
                                                   0x2A6A872A,
                                                   0xEE7FB6CC,
                                                   0x58E6385C,
                                                   0x633A5894,
                                                   0xD6B7231C,
                                                   0xE3E7DD84,
                                                   0x980ACE18,
                                                   0x2F20FD47,
                                                   0x902D30F9,
                                                   0xB2BBC089,
                                                }};
// "PS_CopyBuffer" is a generic copy. One of its uses draws the post-AA scene onto the swapchain, scaled to the window, before the UI.
constexpr uint32_t shader_hash_CopyBuffer = 0xF7085ACD;
// The only two velocity writers, replaced to also write the motion vectors for SR and SMAA T2x (see their shaders). The object pass
// only runs on frames with motion blur on or with a jitter stamp in view+0x120C (see "JitterDetour").
constexpr uint32_t shader_hash_CameraVelocity = 0x524BC7C4;
constexpr uint32_t shader_hash_ObjectVelocity = 0x928DFB65;
// The instanced G-buffer vertex shaders ("MultiModelMatInstancedDrawCallCB") that sway with the wind (m_AnimScale) and project with
// m_ObjToClipMat. The velocity job never selects their static instances (foliage), so we draw their wind motion after them (see
// "DrawWithWindMotion"). The thin line ones also widen lines along their normal (m_RenderFlags 2048, g_VP_ThinLinePixelScale).
// Not included: the two shadow casters, and ten that output world space positions (0x230F9CF8, 0x413A42BD, 0x45B0BAAA, 0x477B247C,
// 0x7DCE3B41, 0x82F9EA04, 0xA16099EE, 0xB75468FD, 0xC818B067, 0xFE77AB9A) for a later stage to project.
const ShaderHashesList shader_hashes_WindThinLineVS = {.vertex_shaders = {
                                                          0x05931D09,
                                                          0x0E7EEF39,
                                                          0x108DDEBB,
                                                          0x11C273E7,
                                                          0x126229C2,
                                                          0x280AFB94,
                                                          0x3227D59B,
                                                          0x3D115BFA,
                                                          0x4013D4A5,
                                                          0x44D324EE,
                                                          0x4802D08F,
                                                          0x4B1D4020,
                                                          0x5287C867,
                                                          0x529409FC,
                                                          0x57AA304B,
                                                          0x5BD7C186,
                                                          0x586D5AB3,
                                                          0x595A25A4,
                                                          0x612AEFFD,
                                                          0x69EFF90C,
                                                          0x6CB2FD09,
                                                          0x716EF4AC,
                                                          0x83E7DC4C,
                                                          0x8A8D3D3F,
                                                          0x8AF735D0,
                                                          0x99B08154,
                                                          0xAB01ECCB,
                                                          0xAE3D8C40,
                                                          0xB17FE8C8,
                                                          0xB2BAAF05,
                                                          0xD0C5F257,
                                                          0xD8D78181,
                                                          0xDA32F44A,
                                                          0xE1FC4B34,
                                                          0xE2A38DE8,
                                                          0xE7BA75E9,
                                                          0xE90DFF0F,
                                                          0xEE7B10BF,
                                                          0xF9C70448,
                                                          0xFC5E02D7,
                                                       }};
const ShaderHashesList shader_hashes_WindVS = {.vertex_shaders = {0xAD08EFB6, 0xB2C4DDE2, 0xCF7CFEED}};
constexpr uint32_t shader_hash_WindMotionVS = CompileTimeStringHash("SO Wind Motion VS");
constexpr uint32_t shader_hash_WindMotionThinLineVS = CompileTimeStringHash("SO Wind Motion Thin Line VS");
constexpr uint32_t shader_hash_WindMotionPS = CompileTimeStringHash("SO Wind Motion PS");
// SR runs on the scene (R11G11B10F, t5) at the post chain's entry, once every scene draw is in. That's the motion blur's color
// downsample with motion blur on, else the exposure downsample "PS_Tex". That one is a generic copy that also runs mid-forward, so we
// recognize it by its target, the t5 of the exposure CS "CS_AverageLumAccum" on the previous frame. The tonemap (scene at t6) is the
// last resort.
constexpr uint32_t shader_hash_MotionBlurDownsampleColor = 0x665173C0;
constexpr uint32_t shader_hash_Tex = 0x6CDD786E;
// "PS_OcclCoverDropouts" draws into the scene once a frame, after the fog and before the transparents. It's the reactive mask's copy
// point because it also runs with the game's Bloom off, which drops the mid-forward "PS_Tex" copy.
constexpr uint32_t shader_hash_OcclCoverDropouts = 0x7B7BCCF2;
constexpr uint32_t shader_hash_AverageLumAccum = 0x0DEE3EB1;
// The bright passes that split the bloom into an opaque part, min(t5, t6), and an alpha part, t5 - min(t5, t6). t5 is the scene's
// exposure downsample and t6 the mid-forward copy (jittered, before SR).
constexpr uint32_t shader_hash_BrightPassOpaque = 0x8EACA7B7;
constexpr uint32_t shader_hash_BrightPassAlpha = 0x6EB0D51C;
constexpr uint32_t shader_hash_CopyVS = CompileTimeStringHash("Copy VS");
constexpr uint32_t shader_hash_ReactiveMask = CompileTimeStringHash("SO Reactive Mask CS");
constexpr uint32_t shader_hash_SRExposure = CompileTimeStringHash("SO SR Exposure CS");
// The Bink video shaders, replaced for AutoHDR (see "Includes/Video.hlsl"). Full-screen movies draw into the swapchain, other uses
// into UI textures.
const ShaderHashesList shader_hashes_Video = {.pixel_shaders = {0x80649033, 0x0FA626B3, 0x11DDCB3A}};
// The game's SMAA runs on the tonemap's output: an edges CS, a weights CS dispatched indirectly over the edge pixels, then the blend
// PS. With SMAA 1x the blend reads a copy of the tonemap's output at t5 and writes the tonemap's target. With T2x it reads the
// tonemap's output at t5 and writes a temp.
constexpr uint32_t shader_hash_SmaaFindEdges = 0x8948AF03;
constexpr uint32_t shader_hash_SmaaComputeWeights = 0x0CC29EC5;
constexpr uint32_t shader_hash_SmaaApplyBlend = 0xD8DB5270;
constexpr uint32_t shader_hash_SmaaPredication = CompileTimeStringHash("SO SMAA Predication CS");
// The game's T2x temporal resolve into the tonemap's target. Without a history, "PS_Tex" copies the blend's temp there instead.
constexpr uint32_t shader_hash_SmaaResolveReproj = 0xFF745C34;
constexpr uint32_t shader_hash_SmaaT2xWeights = CompileTimeStringHash("SO SMAA T2x Blending Weight Calculation PS");
constexpr uint32_t shader_hash_SmaaT2xBlend = CompileTimeStringHash("SO SMAA T2x Neighborhood Blending PS");
constexpr uint32_t shader_hash_SmaaT2xResolve = CompileTimeStringHash("SO SMAA T2x Resolve PS");
// SMAA's and XeGTAO's scratch textures are released after this many presents without them (~5 s at 120 fps), such as with
// "SMAA Enable" or the game's SSAO off, under SR or in menus
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;
// The game's MiniEngine SSAO (CS_SsaoDepthDownsample, Generate, GenerateInterleaved, BlurCombine, Upsample, UpsampleCombine). Only the
// deferred lighting reads its final output (t32), which XeGTAO writes instead, so they are skipped. The depth downsample runs first,
// and none of them run with the game's SSAO off.
constexpr uint32_t shader_hash_SsaoDepthDownsample = 0x172FF9A3;
constexpr uint32_t shader_hashes_Ssao[] = {shader_hash_SsaoDepthDownsample, 0x7770B550, 0xA1CCFEC8, 0xF70ADA39, 0x4750F817, 0x6854DB47};
// "PS_ApplyLightLinkedList", the deferred lighting: t0 linear view depth, t1 world normals, t32 the SSAO, b0 the camera
constexpr uint32_t shader_hash_ApplyLightLinkedList = 0xA5ADD0FE;
constexpr UINT MULTI_PER_VIEWPORT_CB_SLOT = 0; // Rebound PS -> CS for XeGTAO
constexpr UINT AO_BUFFER_SLOT = 32;
// XeGTAO's passes ("Luma_SO_XeGTAO.hlsl"); the two denoisers differ only by "XE_GTAO_FINAL_APPLY". GT-VBAO's visibility bitmask main
// pass replaces XeGTAO's horizons (see "RunXeGTAO"); prefilter, denoise and the knobs stay XeGTAO's.
constexpr uint32_t shader_hash_GTAOPrefilter = CompileTimeStringHash("SO XeGTAO Prefilter Depths CS");
constexpr uint32_t shader_hash_GTAOMain = CompileTimeStringHash("SO XeGTAO Main Pass CS");
constexpr uint32_t shader_hash_GTVBAOMain = CompileTimeStringHash("SO GT-VBAO Main Pass CS");
constexpr uint32_t shader_hash_GTAODenoise1 = CompileTimeStringHash("SO XeGTAO Denoise Pass 1 CS");
constexpr uint32_t shader_hash_GTAODenoise2 = CompileTimeStringHash("SO XeGTAO Denoise Pass 2 CS");
constexpr uint32_t shader_hash_GTAOTemporal = CompileTimeStringHash("SO XeGTAO Temporal CS");
// PSMotionBlurVelocityCB of the camera velocity pass, copied for the AO history ("Luma_SO_XeGTAO.hlsl", "temporal_pass_cs")
constexpr UINT MOTION_BLUR_VELOCITY_CB_SLOT = 2;
constexpr UINT GTAO_TEMPORAL_CB_SLOT = 10; // "LumaGTAOTemporal"

static bool g_hide_ui = false; // Session only, so a restart always has a HUD
static bool g_gtao_enable = true;
static bool g_gtvbao_enable = false;
// Calibration knobs, development and test builds tune them (not persisted)
#if DEVELOPMENT || TEST
static float g_gtao_final_value_power = 1.2f;
static float g_gtvbao_final_value_power = 0.6f;
static float g_gtao_radius_override = 0.f; // > 0 overrides the shader's EFFECT_RADIUS (metres)
static float g_gtao_history_weight = 0.9f; // The AO history's share while SR accumulates, 0 = no history
#else
constexpr float g_gtao_final_value_power = 1.2f;
constexpr float g_gtvbao_final_value_power = 0.6f;
constexpr float g_gtao_radius_override = 0.f;
constexpr float g_gtao_history_weight = 0.9f;
#endif
static bool g_fix_corrupted_save_warning = true;
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false; // Our SMAA T2x (when "SMAA Enable" is on), whatever the game's option
static float g_rcas_sharpness = 0.f;
#if DEVELOPMENT
// Jitter sign (DLSS-Best-Practices JIT-6), found empirically
static bool g_sr_flip_jitter_x = false;
static bool g_sr_flip_jitter_y = false;
// The reactive and T&C masks for FSR, the reactive one for Luma TAA too (see "Luma_SO_ReactiveMask.hlsl")
static bool g_sr_reactive_enable = true;
static float g_sr_reactive_scale = 1.f;
static float g_sr_reactive_threshold = 0.2f;
static float g_sr_tc_scale = 4.f;
static int g_gtao_debug_view = 0; // 0 off, 1 depth gradient, 2 normals, 3 AO x8, 4 edges
// The motion vectors the velocity passes write for SR and SMAA T2x: 0 both passes', 1 the camera's only, 2 the objects' only, 3 none
static int g_mv_mode = 0;
static int g_mv_debug_view = 0;   // Core's debug draw of 1 the motion vectors, 2 the reactive mask, 3 the T&C mask (see "OnPresent")
static bool g_wind_motion = true; // The swaying G-buffer draws' wind motion in the motion vectors (see "DrawWithWindMotion")
static uint32_t g_wind_motion_draws_last_frame = 0;
static uint32_t g_wind_motion_deferred_draws_last_frame = 0; // Of those, recorded on a deferred context
// The last complete frame's, for the MCP (0/1)
static uint32_t g_ssao_chain_last_frame = 0;
static uint32_t g_gtao_ran_last_frame = 0;
static uint32_t g_gtao_history_used_last_frame = 0; // The AO history pass blended a valid history
static uint32_t g_sr_drawn_last_frame = 0;
static uint32_t g_reactive_drawn_last_frame = 0;
static uint32_t g_smaa_ran_last_frame = 0;
static uint32_t g_smaa_t2x_resolved_last_frame = 0;
#else
constexpr bool g_sr_flip_jitter_x = false;
constexpr bool g_sr_flip_jitter_y = false;
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 1.f;
constexpr float g_sr_reactive_threshold = 0.2f;
constexpr float g_sr_tc_scale = 4.f;
constexpr int g_gtao_debug_view = 0;
constexpr int g_mv_mode = 0;
constexpr bool g_wind_motion = true;
#endif

namespace
{
   // The "Sunset.exe" code and data that SR and our SMAA use, as RVAs of the Steam build (TimeDateStamp 0x5C096926). The code is
   // encrypted on disk and unpacked at startup, so we check it against the live bytes.
   struct GameAddresses
   {
      uint8_t* jitter = nullptr;                      // void(View*, float* jx, float* jy): the camera view's projection jitter, NDC
      uint8_t* frame_params = nullptr;                // void(packet*): render command 49, copies the frame packet for the render thread
      const int32_t* game_frame = nullptr;            // The frame counter the jitter stamps into view+0x120C
      const int32_t* render_frame = nullptr;          // The render thread's copy of it, for the frame it draws
      int32_t* render_aa_option = nullptr;            // The render thread's copy of the "Anti-Aliasing" option (from the frame packet), which the SMAA and motion blur passes read
      const int32_t* debug_render_mode = nullptr;     // The game's jitter needs it under 2
      const uint8_t* skip_smaa = nullptr;             // A settings flag that skips SMAA and the game's jitter
      const uint8_t* shared_render_buffers = nullptr; // The "RenderBuffers" of the game's camera views (view+0x1160)
      uint8_t* save_entry_is_file = nullptr;          // bool(entry*): the save scans' "the found file isn't a directory" (see "SaveEntryIsFileDetour")
   };
   // The "Anti-Aliasing" option's values (game global 0x42AED00)
   constexpr int32_t AA_OPTION_OFF = 0;
   constexpr int32_t AA_OPTION_SMAA = 1;
   constexpr int32_t AA_OPTION_SMAA_T2X = 2;

   GameAddresses game_addresses; // Set right before the hooks are installed (the detours read it)

   // The jitter the hook produced for a game frame, with the camera values FSR needs. The render thread looks up the frame it draws.
   struct JitterRecord
   {
      int32_t frame = -1;
      float x = 0.f; // Pixels, +x right
      float y = 0.f; // Pixels, +y down
      float near_plane = 0.f;
      float far_plane = 0.f;
      float tan_half_fov_y = 0.f;
   };
   // The game thread can run a frame or two ahead of the render thread
   struct JitterHistory
   {
      std::shared_mutex mutex;
      std::array<JitterRecord, 4> records;
   } jitter_history;

   // Set at present. "VANILLA_JITTER" keeps the game's own jitter (with "SMAA Enable" off). "NO_JITTER" gives no jitter and no stamp,
   // for our SMAA 1x: the game's own jitter would stamp the frame, which turns its T2x resolve on whatever the option.
   // "STAMP_ONLY_JITTER" stamps without an offset (SR before its first drawn frame) and "SMAA_T2X_JITTER" gives SMAA T2x's two phases.
   // A positive value is the Halton phase count.
   constexpr int VANILLA_JITTER = -1;
   constexpr int NO_JITTER = -3;
   constexpr int STAMP_ONLY_JITTER = 0;
   constexpr int SMAA_T2X_JITTER = -2;
   std::atomic<int> g_jitter_phases = VANILLA_JITTER;
   // The "Anti-Aliasing" option the game's SMAA (and the motion blur's T2x mask) see in place of the game's: off under SR, SMAA or T2x
   // with our SMAA, and the game's own ("RENDER_AA_GAME") otherwise. We write it into the render thread's copy after each frame packet
   // copy, so the game's option, its menu and the screens that force SMAA keep their own value.
   constexpr int32_t RENDER_AA_GAME = -1;
   std::atomic<int32_t> g_render_aa_option = RENDER_AA_GAME;

   using JitterFunc = void (*)(uint8_t* view, float* jx, float* jy);
   JitterFunc jitter_original = nullptr;
   using FrameParamsFunc = void (*)(int64_t packet);
   FrameParamsFunc frame_params_original = nullptr;
   using SaveEntryFunc = bool (*)(const uint8_t* entry);
   SaveEntryFunc save_entry_is_file_original = nullptr;

   // The save scans (0x1880F70 and 0x18815A3) load every file of the save folder as a slot, but the two settings files. Steam Cloud's
   // "steam_autocloud.vdf" then becomes a slot that fails to load, the "corrupted save" warning at every start. Only the ".save" files the
   // game writes count as slots here.
   bool SaveEntryIsFileDetour(const uint8_t* entry)
   {
      if (!save_entry_is_file_original(entry))
         return false;
      if (!g_fix_corrupted_save_warning)
         return true;
      const std::wstring_view name = reinterpret_cast<const wchar_t*>(entry + 0x34); // WIN32_FIND_DATAW::cFileName
      constexpr std::wstring_view save_extension = L".save";
      return name.size() >= save_extension.size() && _wcsicmp(name.data() + name.size() - save_extension.size(), save_extension.data()) == 0;
   }

   void FrameParamsDetour(int64_t packet)
   {
      frame_params_original(packet);
      if (const int32_t aa_option = g_render_aa_option.load(std::memory_order_relaxed); aa_option != RENDER_AA_GAME)
      {
         *game_addresses.render_aa_option = aa_option;
      }
   }

   // With SR or our SMAA T2x, the main scene view gets our jitter and the frame stamp in view+0x120C, which the object velocity pass needs
   // with motion blur off. Only game camera views call it (not shadow, reflection or UI views).
   void JitterDetour(uint8_t* view, float* jx, float* jy)
   {
      const int phases = g_jitter_phases.load(std::memory_order_relaxed);
      // Our SMAA T2x keeps the game's jitter conditions (debug render mode, skip flag), but not its fade out in motion (view+0x1210)
      if (phases == VANILLA_JITTER || (phases == SMAA_T2X_JITTER && (*game_addresses.debug_render_mode >= 2 || *game_addresses.skip_smaa != 0)))
      {
         jitter_original(view, jx, jy);
         return;
      }
      // Only the main scene view gets our jitter: the one with the shared render buffers and a perspective projection (flag bit 1 =
      // orthographic). The others get none, since the game's own would follow the game's option, which Luma never writes.
      if (phases == NO_JITTER || *reinterpret_cast<const uint8_t* const*>(view + 0x1160) != game_addresses.shared_render_buffers || (*reinterpret_cast<const uint32_t*>(view + 0x364) & 2) != 0)
      {
         *jx = 0.f;
         *jy = 0.f;
         return;
      }
      const int32_t frame = *game_addresses.game_frame;
      *reinterpret_cast<int32_t*>(view + 0x120C) = frame;
      // SMAA T2x moves the projection by (-0.25, -0.25) then (0.25, 0.25) pixels (y down), for "SMAA.hlsl"'s subsample indices 1 and 2.
      // That is its table read with y up, which measured better in our SMAA tests, as in Borderlands 2.
      std::array<float, 2> offset = {};
      if (phases > 0)
      {
         const unsigned int phase = unsigned(frame) % unsigned(phases);
         offset = {SR::HaltonSequence(phase, 2), SR::HaltonSequence(phase, 3)};
      }
      else if (phases == SMAA_T2X_JITTER)
      {
         const float smaa_t2x_offset = SMAAT2xFrames::JitterShift(int(frame & 1));
         offset = {smaa_t2x_offset, smaa_t2x_offset};
      }
      const JitterRecord record = {
         .frame = frame,
         .x = offset[0],
         .y = offset[1],
         // The camera block still holds the previous frame's projection here: close enough for FSR's near, far and FOV
         .near_plane = *reinterpret_cast<const float*>(view + 0x330),
         .far_plane = *reinterpret_cast<const float*>(view + 0x334),
         .tan_half_fov_y = *reinterpret_cast<const float*>(view + 0x35C),
      };
      // Over the view rect (the render size), NDC y up
      *jx = 2.f * record.x / *reinterpret_cast<const float*>(view + 0x388);
      *jy = -2.f * record.y / *reinterpret_cast<const float*>(view + 0x38C);
      const std::unique_lock lock(jitter_history.mutex);
      jitter_history.records[unsigned(frame) % jitter_history.records.size()] = record;
   }

   // The jitter the hook produced for the frame the render thread draws, if it ran for it
   std::optional<JitterRecord> FindRenderFrameJitter()
   {
      const int32_t render_frame = *game_addresses.render_frame;
      const std::shared_lock lock(jitter_history.mutex);
      const JitterRecord& record = jitter_history.records[unsigned(render_frame) % jitter_history.records.size()];
      if (record.frame != render_frame)
         return std::nullopt;
      return record;
   }
} // namespace

struct SunsetOverdriveGameDeviceData final : public GameDeviceData
{
   bool sr_active = false; // Latched at present for the next frame
   bool sr_tried = false;  // SR's "Draw" ran this frame (once, also while Luma TAA compiles and passes the color through)
   // R16G16_FLOAT motion vectors at the velocity target's size, drawn by the velocity passes
   TextureViews motion_vectors;
   bool motion_vectors_drawn = false;             // This frame
   com_ptr<ID3D11ShaderResourceView> depth_srv;   // This frame's D32S8 scene depth (t0 of the camera velocity pass)
   com_ptr<ID3D11Buffer> motion_blur_velocity_cb; // A copy of the camera velocity pass's b2, taken when it draws the motion vectors
   bool motion_blur_velocity_cb_copied = false;   // This frame
   // The swaying G-buffer draws' wind motion (R32G32_UINT, see "Luma_SO_WindMotionVectors.hlsl") at the motion vectors' size, cleared
   // at present. The G-buffer may be recorded on deferred contexts: the mutex guards the views against their recreation at present.
   struct WindMotion
   {
      std::shared_mutex mutex;
      TextureViews views;
   } wind_motion;
   com_ptr<ID3D11DepthStencilState> wind_motion_depth_stencil_state;
   com_ptr<ID3D11RasterizerState> wind_motion_rasterizer_state;
   std::atomic<uint32_t> wind_motion_draws = 0;
   std::atomic<uint32_t> wind_motion_deferred_draws = 0;
   com_ptr<ID3D11Resource> exposure_downsample; // t5 of "CS_AverageLumAccum" when it last ran
   bool sr_output_recreated = false;
   // The scene before SR at the exposure downsample's size, drawn as the game's "PS_Tex" (bilinear), for the bloom's opaque/alpha split
   TextureViews bloom_split_scene;
   uint32_t bloom_split_scene_frame = UINT32_MAX; // FrameIndex it was drawn on
   JitterRecord camera;                           // The last one found for a drawn frame (FSR fails without a FOV)
   // The reactive and T&C masks (FSR, Luma TAA the reactive one): the scene before the transparent phase, copied this frame, the masks
   // at its size, and the scene's difference from it on this frame and the last one (ping-pong, [reactive_difference_index] is this one)
   TextureViews reactive_opaque_scene;
   bool reactive_opaque_scene_copied = false;
   TextureViews reactive_mask;
   TextureViews tc_mask;
   TextureViews reactive_difference[2];
   uint32_t reactive_difference_index = 0;
   uint32_t reactive_difference_frame = UINT32_MAX;       // FrameIndex of the last difference: the reactive mask is 0 unless it was the previous frame
   com_ptr<ID3D11ShaderResourceView> exposure_buffer_srv; // The tonemap's g_AdaptedLumBuffer (t7, [1] = exposure), the last time it ran
   TextureViews sr_exposure;                              // FSR's 1x1 exposure (see "Luma_SO_SRExposure.hlsl")

   // RCAS sharpens the tonemap's output into this, which the copy onto the swapchain then reads
   TextureViews rcas_output;

   // SMAA's predication edge-ness at the scene's size
   TextureViews smaa_predication;
   uint32_t smaa_last_frame = 0;                     // FrameIndex of SMAA's last run, for "IDLE_RELEASE_FRAMES"
   uint32_t smaa_compute_skipped_frame = UINT32_MAX; // FrameIndex of the last frame the game's SMAA edges and weights were skipped

   // Whether our SMAA T2x is on, latched at present, and SMAA's output of this frame and of the previous one (gamma 2.2 decoded RGB).
   // "frame" starts past any FrameIndex: it is compared to this frame's.
   bool t2x_active = false;
   SMAAT2xFrames t2x_frames = {.frame = UINT32_MAX};

   // XeGTAO scratch at the SSAO texture's size: the R32F view depth pyramid (XE_GTAO_DEPTH_MIP_LEVELS), the R8G8 AO + edges
   // ping-pong, and the R16G16_FLOAT (AO, view Z) history ping-pong, created on the first frame SR accumulates
   struct GTAOScratch
   {
      com_ptr<ID3D11Texture2D> depth_mips;
      com_ptr<ID3D11ShaderResourceView> depth_mips_srv;
      std::array<com_ptr<ID3D11UnorderedAccessView>, 5> depth_mip_uavs;
      std::array<TextureViews, 2> working;
      std::array<TextureViews, 2> history;
      uint32_t history_index = 0;          // The one written last
      uint32_t history_frame = UINT32_MAX; // FrameIndex of that write: the history restarts unless it was the previous frame
      com_ptr<ID3D11Buffer> temporal_cb;   // "LumaGTAOTemporal" (b10)
      // A UAV on the game's SSAO texture (it holds the resource, so its address can't be reused)
      com_ptr<ID3D11UnorderedAccessView> ssao_uav;
   } gtao_scratch;
   uint32_t gtao_last_frame = 0;           // FrameIndex of XeGTAO's last run, for "IDLE_RELEASE_FRAMES"
   bool ssao_chain_ran_this_frame = false; // The game's SSAO is on
   bool gtao_tried_this_frame = false;
   bool gtao_history_blended_this_frame = false; // The AO history pass ran with a valid history
   bool gtao_succeeded = false;                  // On the last try: the vanilla chain is skipped while true
};

class SunsetOverdrive final : public Game
{
public:
   void OnInit(bool async) override
   {
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      // The scene copy and videos onto the swapchain pre-scale by GamePaperWhite/UIPaperWhite, so the Scaleform UI drawn raw on top
      // gets its own paper white (Includes/Common.hlsl)
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');
      // 0 stays selectable as the vanilla reference every HDR change gets compared against (Includes/ToneMap.hlsl)
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", '1', true, false, "0 - Vanilla SDR\n1 - Luma HDR", 1},
         {"XE_GTAO_QUALITY", '3', true, false, "XeGTAO quality (slice count)\n0 - Low\n1 - Medium\n2 - High\n3 - Very High\n4 - Ultra", 4},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      // The embedded engine shaders bind b0-b3 (material shaders are unverified)
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // Manual paper white sliders, not the OS reference level. Core shows the UI one on UI_DRAW_TYPE >= 1.
      use_os_reference_white_level = false;

      default_luma_global_game_settings = {
         .Dithering = 1.f,
         .ColorGradingIntensity = 1.f,
         .BloomIntensity = 1.f,
         .LensFlareIntensity = 1.f,
         .VignetteIntensity = 1.f,
         .FilmGrainIntensity = 1.f,
         .Exposure = 1.f,
         .Contrast = 1.f,
         .Saturation = 1.f,
         .HighlightsDesaturation = 0.f,
         .VideoAutoHDREnable = 1.f,
         .VideoAutoHDRBoost = 0.5f,
      };
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      native_shaders_definitions.emplace(shader_hash_SmaaPredication, ShaderDefinition{"Luma_SO_SMAAPredication", reshade::api::pipeline_subobject_type::compute_shader});
      // SMAA T2x's own passes ("SMAA_T2X" in "Luma_SMAA_impl.hlsl"). The edge detection and the vertex shaders are 1x's.
      native_shaders_definitions.emplace(shader_hash_SmaaT2xWeights, ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_blending_weight_calculation_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(shader_hash_SmaaT2xBlend, ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_neighborhood_blending_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(shader_hash_SmaaT2xResolve, ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_resolve_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(shader_hash_ReactiveMask, ShaderDefinition{"Luma_SO_ReactiveMask", reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(shader_hash_SRExposure, ShaderDefinition{"Luma_SO_SRExposure", reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(shader_hash_WindMotionVS, ShaderDefinition{"Luma_SO_WindMotionVectors", reshade::api::pipeline_subobject_type::vertex_shader, nullptr, "main_vs", {{"THIN_LINE", "0"}}});
      native_shaders_definitions.emplace(shader_hash_WindMotionThinLineVS, ShaderDefinition{"Luma_SO_WindMotionVectors", reshade::api::pipeline_subobject_type::vertex_shader, nullptr, "main_vs", {{"THIN_LINE", "1"}}});
      native_shaders_definitions.emplace(shader_hash_WindMotionPS, ShaderDefinition{"Luma_SO_WindMotionVectors", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "main_ps"});
      native_shaders_definitions.emplace(shader_hash_GTAOPrefilter, ShaderDefinition{"Luma_SO_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "prefilter_depths16x16_cs"});
      native_shaders_definitions.emplace(shader_hash_GTAOMain, ShaderDefinition{"Luma_SO_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "main_pass_cs"});
      native_shaders_definitions.emplace(shader_hash_GTVBAOMain, ShaderDefinition{"Luma_SO_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "gtvbao_main_pass_cs"});
      native_shaders_definitions.emplace(shader_hash_GTAODenoise1, ShaderDefinition{"Luma_SO_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "0"}}});
      native_shaders_definitions.emplace(shader_hash_GTAODenoise2, ShaderDefinition{"Luma_SO_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "1"}}});
      native_shaders_definitions.emplace(shader_hash_GTAOTemporal, ShaderDefinition{"Luma_SO_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "temporal_pass_cs"});

#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"hide_ui", &g_hide_ui}, {"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"gtao_enable", &g_gtao_enable}, {"gtvbao_enable", &g_gtvbao_enable},
         {"fix_corrupted_save_warning", &g_fix_corrupted_save_warning}, {"sr_flip_jitter_x", &g_sr_flip_jitter_x}, {"sr_flip_jitter_y", &g_sr_flip_jitter_y}, {"sr_reactive_enable", &g_sr_reactive_enable}, { "wind_motion",
            &g_wind_motion }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"gtao_final_value_power", &g_gtao_final_value_power, 0.3f, 4.5f}, {"gtvbao_final_value_power", &g_gtvbao_final_value_power, 0.3f, 4.5f},
         {"gtao_radius_override", &g_gtao_radius_override, 0.f, 5.f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f},
         {"sr_tc_scale", &g_sr_tc_scale, 0.f, 16.f}, {"gtao_history_weight", &g_gtao_history_weight, 0.f, 0.98f}});
      Mcp::RegisterInts({{"gtao_debug_view", &g_gtao_debug_view, 0, 4}, {"mv_mode", &g_mv_mode, 0, 3}, {"mv_debug_view", &g_mv_debug_view, 0, 3}});
      Mcp::RegisterCounters({{"ssao.chain_ran", &g_ssao_chain_last_frame}, {"gtao.ran", &g_gtao_ran_last_frame}, {"sr.drawn", &g_sr_drawn_last_frame}, {"reactive.drawn", &g_reactive_drawn_last_frame},
         {"smaa.ran", &g_smaa_ran_last_frame}, {"smaa.t2x_resolved", &g_smaa_t2x_resolved_last_frame}, {"wind_motion.draws", &g_wind_motion_draws_last_frame}, {"gtao.history_used", &g_gtao_history_used_last_frame},
         { "wind_motion.deferred_draws",
            &g_wind_motion_deferred_draws_last_frame }});
      // "gtao.output" is the game's SSAO texture, which XeGTAO's last denoiser writes
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("sr.motion_vectors", motion_vectors.texture), MCP_GAME_TEXTURE("sr.reactive_mask", reactive_mask.texture), MCP_GAME_TEXTURE("sr.tc_mask", tc_mask.texture), MCP_GAME_TEXTURE("sr.reactive_opaque_scene", reactive_opaque_scene.texture),
         MCP_GAME_TEXTURE("sr.exposure", sr_exposure.texture), MCP_GAME_TEXTURE("smaa.predication", smaa_predication.texture), MCP_GAME_TEXTURE("gtao.depth_mips", gtao_scratch.depth_mips),
         MCP_GAME_TEXTURE("gtao.working_0", gtao_scratch.working[0].texture), MCP_GAME_TEXTURE("gtao.working_1", gtao_scratch.working[1].texture), MCP_GAME_TEXTURE("gtao.output", gtao_scratch.ssao_uav),
         MCP_GAME_TEXTURE("sr.wind_motion", wind_motion.views.texture), MCP_GAME_TEXTURE("gtao.history_0", gtao_scratch.history[0].texture), MCP_GAME_TEXTURE("gtao.history_1", gtao_scratch.history[1].texture),
         MCP_GAME_TEXTURE("sr.bloom_split_scene", bloom_split_scene.texture), MCP_GAME_TEXTURE("sr.reactive_difference_0", reactive_difference[0].texture), MCP_GAME_TEXTURE("sr.reactive_difference_1", reactive_difference[1].texture),
         MCP_GAME_TEXTURE("rcas.output", rcas_output.texture), MCP_GAME_TEXTURE("smaa.t2x_0", t2x_frames.textures[0]), MCP_GAME_TEXTURE("smaa.t2x_1", t2x_frames.textures[1])});
#endif
   }

   static SunsetOverdriveGameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<SunsetOverdriveGameDeviceData*>(device_data.game);
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto* const game_device_data = new SunsetOverdriveGameDeviceData;
      device_data.game = game_device_data;
      // The wind motion draws where its G-buffer draw just wrote depth (GREATER_EQUAL, reversed Z), without writing it. The bias (16
      // ulps toward the camera) covers our vertex shader's rounding against the game's.
      const D3D11_DEPTH_STENCIL_DESC depth_stencil_desc = {.DepthEnable = TRUE, .DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO, .DepthFunc = D3D11_COMPARISON_GREATER_EQUAL};
      native_device->CreateDepthStencilState(&depth_stencil_desc, &game_device_data->wind_motion_depth_stencil_state);
      const D3D11_RASTERIZER_DESC rasterizer_desc = {.FillMode = D3D11_FILL_SOLID, .CullMode = D3D11_CULL_NONE, .DepthBias = 16, .DepthClipEnable = TRUE};
      native_device->CreateRasterizerState(&rasterizer_desc, &game_device_data->wind_motion_rasterizer_state);
   }

   // Draws a velocity pass with the motion vectors added as the shaders' extra output (RT2 of the camera pass, RT1 of the object
   // pass), then restores the game's targets
   static DrawOrDispatchOverrideType DrawVelocityWithMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, SunsetOverdriveGameDeviceData* game_device_data, std::function<void()>* original_draw_dispatch_func, bool camera_pass)
   {
      const UINT slot = (camera_pass ? 2 : 1);
      com_ptr<ID3D11RenderTargetView> rtvs[2];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(slot, &rtvs[0], &dsv);
      ID3D11RenderTargetView* const velocity_rtv = rtvs[slot - 1].get();
      if (!velocity_rtv || !original_draw_dispatch_func || !*original_draw_dispatch_func)
         return DrawOrDispatchOverrideType::None;
      // The camera pass runs first and starts the frame's motion vectors at the velocity target's size
      if (camera_pass)
      {
         const uint2 size = GetViewTextureSize(velocity_rtv);
         if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data->motion_vectors))
            return DrawOrDispatchOverrideType::None;
         // Stencil rejected pixels (depth-stencil state 1 is unverified) stay still
         constexpr float zero[4] = {};
         native_device_context->ClearRenderTargetView(game_device_data->motion_vectors.rtv.get(), zero);
         game_device_data->motion_vectors_drawn = true;
         // The AO history needs this camera at the deferred lighting, by when the game's buffer may hold another view's
         com_ptr<ID3D11Buffer> velocity_cb;
         native_device_context->PSGetConstantBuffers(MOTION_BLUR_VELOCITY_CB_SLOT, 1, &velocity_cb);
         if (velocity_cb)
         {
            auto& copy = game_device_data->motion_blur_velocity_cb;
            D3D11_BUFFER_DESC velocity_cb_desc;
            velocity_cb->GetDesc(&velocity_cb_desc);
            D3D11_BUFFER_DESC copy_desc = {};
            if (copy)
            {
               copy->GetDesc(&copy_desc);
            }
            if (copy_desc.ByteWidth != velocity_cb_desc.ByteWidth)
            {
               copy = nullptr;
               const D3D11_BUFFER_DESC desc = {.ByteWidth = velocity_cb_desc.ByteWidth, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
               native_device->CreateBuffer(&desc, nullptr, &copy);
            }
            game_device_data->motion_blur_velocity_cb_copied = copy != nullptr;
            if (copy)
            {
               native_device_context->CopyResource(copy.get(), velocity_cb.get());
            }
         }
      }
      else if (!game_device_data->motion_vectors_drawn)
      {
         return DrawOrDispatchOverrideType::None;
      }
      // "MV Mode": the excluded pass draws as vanilla, leaving the camera's motion (or none) under it
      if (g_mv_mode == 3 || g_mv_mode == (camera_pass ? 2 : 1))
         return DrawOrDispatchOverrideType::None;
      ID3D11RenderTargetView* draw_rtvs[] = {rtvs[0].get(), rtvs[1].get(), nullptr};
      draw_rtvs[slot] = game_device_data->motion_vectors.rtv.get();
      native_device_context->OMSetRenderTargets(slot + 1, draw_rtvs, dsv.get());
      // The camera pass adds the wind motion (t1, free in the game's pass) where its depth still matches. The views are only recreated at
      // present, on this immediate context.
      com_ptr<ID3D11ShaderResourceView> game_wind_slot_srv;
      if (camera_pass)
      {
         native_device_context->PSGetShaderResources(1, 1, &game_wind_slot_srv);
         ID3D11ShaderResourceView* const wind_motion_srv = (g_wind_motion ? game_device_data->wind_motion.views.srv.get() : nullptr);
         native_device_context->PSSetShaderResources(1, 1, &wind_motion_srv);
      }
      (*original_draw_dispatch_func)();
      if (camera_pass)
      {
         ID3D11ShaderResourceView* const restored_srv = game_wind_slot_srv.get();
         native_device_context->PSSetShaderResources(1, 1, &restored_srv);
      }
      native_device_context->OMSetRenderTargets(slot, draw_rtvs, dsv.get());
      return DrawOrDispatchOverrideType::Replaced;
   }

   // Draws a swaying instanced G-buffer draw, then its wind motion into "wind_motion" with our vertex shader on the same geometry,
   // instances, constant buffers (b0, b1) and vertex buffers (t55-t57), and the game's depth (see "Luma_SO_WindMotionVectors.hlsl")
   static DrawOrDispatchOverrideType DrawWithWindMotion(ID3D11DeviceContext* native_device_context, const DeviceData& device_data, SunsetOverdriveGameDeviceData* game_device_data, std::function<void()>* original_draw_dispatch_func, bool thin_line)
   {
      if (!original_draw_dispatch_func || !*original_draw_dispatch_func)
         return DrawOrDispatchOverrideType::None;
      std::array<com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> game_rtvs;
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &game_rtvs[0], &dsv);
      if (!game_rtvs[0] || !game_rtvs[1] || !dsv)
         return DrawOrDispatchOverrideType::None;
      // The G-buffer: normals (RT0) and albedo (RT1). The same shaders also draw elsewhere (reflections, other views).
      D3D11_RENDER_TARGET_VIEW_DESC normals_desc;
      D3D11_RENDER_TARGET_VIEW_DESC albedo_desc;
      game_rtvs[0]->GetDesc(&normals_desc);
      game_rtvs[1]->GetDesc(&albedo_desc);
      if (normals_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || albedo_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)
         return DrawOrDispatchOverrideType::None;
      com_ptr<ID3D11RenderTargetView> wind_motion_rtv;
      {
         const std::shared_lock lock(game_device_data->wind_motion.mutex);
         wind_motion_rtv = game_device_data->wind_motion.views.rtv;
      }
      if (!wind_motion_rtv || GetViewTextureSize(wind_motion_rtv.get()) != GetViewTextureSize(game_rtvs[0].get()))
         return DrawOrDispatchOverrideType::None;
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const wind_motion_vs = FindShader(device_data.native_vertex_shaders, (thin_line ? shader_hash_WindMotionThinLineVS : shader_hash_WindMotionVS));
      auto* const wind_motion_ps = FindShader(device_data.native_pixel_shaders, shader_hash_WindMotionPS);
      if (!wind_motion_vs || !wind_motion_ps)
         return DrawOrDispatchOverrideType::None;

      (*original_draw_dispatch_func)();

      com_ptr<ID3D11VertexShader> game_vs;
      com_ptr<ID3D11PixelShader> game_ps;
      com_ptr<ID3D11BlendState> game_blend_state;
      FLOAT game_blend_factor[4];
      UINT game_sample_mask;
      com_ptr<ID3D11DepthStencilState> game_depth_stencil_state;
      UINT game_stencil_ref;
      com_ptr<ID3D11RasterizerState> game_rasterizer_state;
      native_device_context->VSGetShader(&game_vs, nullptr, nullptr);
      native_device_context->PSGetShader(&game_ps, nullptr, nullptr);
      native_device_context->OMGetBlendState(&game_blend_state, game_blend_factor, &game_sample_mask);
      native_device_context->OMGetDepthStencilState(&game_depth_stencil_state, &game_stencil_ref);
      native_device_context->RSGetState(&game_rasterizer_state);

      // Opaque: the game's blend can't apply to an integer target
      ID3D11RenderTargetView* const wind_motion_rtv_ptr = wind_motion_rtv.get();
      native_device_context->OMSetRenderTargets(1, &wind_motion_rtv_ptr, dsv.get());
      native_device_context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
      native_device_context->OMSetDepthStencilState(game_device_data->wind_motion_depth_stencil_state.get(), 0);
      native_device_context->RSSetState(game_device_data->wind_motion_rasterizer_state.get());
      native_device_context->VSSetShader(wind_motion_vs, nullptr, 0);
      native_device_context->PSSetShader(wind_motion_ps, nullptr, 0);
      (*original_draw_dispatch_func)();

      // Up to the last bound target, so pixel shader UAVs past them stay bound
      ID3D11RenderTargetView* restored_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      UINT restored_rtv_count = 0;
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
      {
         restored_rtvs[i] = game_rtvs[i].get();
         restored_rtv_count = (restored_rtvs[i] ? i + 1 : restored_rtv_count);
      }
      native_device_context->OMSetRenderTargets(restored_rtv_count, restored_rtvs, dsv.get());
      native_device_context->OMSetBlendState(game_blend_state.get(), game_blend_factor, game_sample_mask);
      native_device_context->OMSetDepthStencilState(game_depth_stencil_state.get(), game_stencil_ref);
      native_device_context->RSSetState(game_rasterizer_state.get());
      native_device_context->VSSetShader(game_vs.get(), nullptr, 0);
      native_device_context->PSSetShader(game_ps.get(), nullptr, 0);
#if DEVELOPMENT
      ++game_device_data->wind_motion_draws;
      if (native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         ++game_device_data->wind_motion_deferred_draws;
      }
#endif
      return DrawOrDispatchOverrideType::Replaced;
   }

   // FSR and Luma TAA read the reactive mask (DLSS's presets and XeSS ignore it)
   static bool UsesReactiveMask(const DeviceData& device_data)
   {
      return g_sr_reactive_enable && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
   }

   // Dispatches "cs" with "uavs" from u0 and "srvs" from t0, between a cache and a restore of the compute state ("bind_constants", if
   // any, runs after the cache so the restore undoes it). The UAVs are bound first: nothing else may alias them.
   static void DispatchCompute(ID3D11DeviceContext* native_device_context, const DeviceData& device_data, ID3D11ComputeShader* cs, std::initializer_list<ID3D11UnorderedAccessView*> uavs, std::span<ID3D11ShaderResourceView* const> srvs, uint2 groups, const std::function<void()>& bind_constants = {})
   {
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      if (bind_constants)
      {
         bind_constants();
      }
      native_device_context->CSSetUnorderedAccessViews(0, UINT(uavs.size()), uavs.begin(), nullptr);
      native_device_context->CSSetShaderResources(0, UINT(srvs.size()), srvs.data());
      native_device_context->CSSetShader(cs, nullptr, 0);
      native_device_context->Dispatch(groups.x, groups.y, 1);
      compute_state.Restore(native_device_context);
   }

   // The reactive and T&C masks from the scene's change since the copy before the transparent phase (see "Luma_SO_ReactiveMask.hlsl")
   static bool DrawReactiveMask(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData* cmd_list_data, DeviceData* device_data, SunsetOverdriveGameDeviceData* game_device_data, ID3D11ShaderResourceView* scene_srv, uint2 size)
   {
      if (GetViewTextureSize(game_device_data->reactive_opaque_scene.srv.get()) != size || GetViewTextureSize(game_device_data->motion_vectors.srv.get()) != size)
         return false;
      constexpr UINT mask_bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R8_UNORM, mask_bind_flags, &game_device_data->reactive_mask) || !EnsureTextureViews(native_device, size, DXGI_FORMAT_R8_UNORM, mask_bind_flags, &game_device_data->tc_mask))
         return false;
      // The reactive mask compares with the last frame's difference: none (the mask is 0) after a frame without it, a reset or a recreation
      bool history_valid = game_device_data->reactive_difference_frame + 1 == cb_luma_global_settings.FrameIndex && !device_data->force_reset_sr;
      for (TextureViews& difference : game_device_data->reactive_difference)
      {
         const ID3D11Texture2D* const previous_texture = difference.texture.get();
         if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R8_UNORM, mask_bind_flags, &difference))
            return false;
         history_valid = history_valid && difference.texture.get() == previous_texture;
      }
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const reactive_mask_cs = FindShader(device_data->native_compute_shaders, shader_hash_ReactiveMask);
      if (!reactive_mask_cs)
         return false;
      game_device_data->reactive_difference_index ^= 1;
      const TextureViews& difference = game_device_data->reactive_difference[game_device_data->reactive_difference_index];
      const TextureViews& previous_difference = game_device_data->reactive_difference[game_device_data->reactive_difference_index ^ 1];
      ID3D11ShaderResourceView* const srvs[5] = {game_device_data->reactive_opaque_scene.srv.get(), scene_srv, game_device_data->exposure_buffer_srv.get(), previous_difference.srv.get(), game_device_data->motion_vectors.srv.get()};
      DispatchCompute(native_device_context, *device_data, reactive_mask_cs, {game_device_data->reactive_mask.uav.get(), game_device_data->tc_mask.uav.get(), difference.uav.get()}, srvs, uint2{(size.x + 7) / 8, (size.y + 7) / 8}, [&]()
         { SetLumaConstantBuffers(native_device_context, *cmd_list_data, *device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, std::bit_cast<uint32_t>(g_sr_tc_scale), 0, (history_valid ? g_sr_reactive_scale : 0.f), g_sr_reactive_threshold); });
      game_device_data->reactive_difference_frame = cb_luma_global_settings.FrameIndex;
      return true;
   }

   // The reactive mask's "before": the scene after the fog and the occlusion dropouts, before the transparents and VFX (see
   // "shader_hash_OcclCoverDropouts")
   static void CopyReactiveOpaqueScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ID3D11Resource* scene, SunsetOverdriveGameDeviceData* game_device_data)
   {
      com_ptr<ID3D11Texture2D> scene_texture;
      if (!game_device_data->motion_vectors_drawn || !scene || FAILED(scene->QueryInterface(&scene_texture)))
         return;
      D3D11_TEXTURE2D_DESC scene_desc;
      scene_texture->GetDesc(&scene_desc);
      const uint2 size = {scene_desc.Width, scene_desc.Height};
      if (scene_desc.Format != DXGI_FORMAT_R11G11B10_FLOAT || size != GetViewTextureSize(game_device_data->motion_vectors.rtv.get()))
         return;
      if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE, &game_device_data->reactive_opaque_scene))
         return;
      native_device_context->CopyResource(game_device_data->reactive_opaque_scene.texture.get(), scene);
      game_device_data->reactive_opaque_scene_copied = true;
   }

   // DLSS, FSR, XeSS or Luma TAA on the scene before the post chain reads it, written back in place. "split_bloom" means the bloom's bright
   // passes are still to come, which isn't the case at the tonemap.
   static void DrawSR(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData* cmd_list_data, DeviceData* device_data, SunsetOverdriveGameDeviceData* game_device_data, ID3D11ShaderResourceView* scene_srv, bool split_bloom)
   {
      if (!scene_srv || !game_device_data->motion_vectors_drawn || !game_device_data->depth_srv)
         return;
      com_ptr<ID3D11Resource> depth;
      game_device_data->depth_srv->GetResource(&depth);
      com_ptr<ID3D11Resource> scene_resource;
      scene_srv->GetResource(&scene_resource);
      com_ptr<ID3D11Texture2D> scene;
      if (FAILED(scene_resource->QueryInterface(&scene)))
         return;
      D3D11_TEXTURE2D_DESC scene_desc;
      scene->GetDesc(&scene_desc);
      // Held to the end: a present can't switch the SR meanwhile
      const SRDrawLock sr = LockSRForDraw(*device_data);
      SR::InstanceData* const sr_instance_data = sr.instance_data;
      const uint2 scene_size = {scene_desc.Width, scene_desc.Height};
      const bool scene_matches_motion_vectors = scene_desc.Format == DXGI_FORMAT_R11G11B10_FLOAT && scene_size == GetViewTextureSize(game_device_data->motion_vectors.rtv.get());
      if (!sr_instance_data || !scene_matches_motion_vectors || (std::min)(scene_size.x, scene_size.y) < sr_instance_data->min_resolution)
         return;

      // The scene's format, so the output is copied back as is
      D3D11_TEXTURE2D_DESC output_desc = {};
      if (device_data->sr_output_color)
      {
         device_data->sr_output_color->GetDesc(&output_desc);
      }
      if (output_desc.Width != scene_desc.Width || output_desc.Height != scene_desc.Height)
      {
         device_data->sr_output_color = nullptr;
         output_desc = {.Width = scene_desc.Width, .Height = scene_desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = scene_desc.Format, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
         if (FAILED(native_device->CreateTexture2D(&output_desc, nullptr, &device_data->sr_output_color)))
         {
            device_data->sr_suppressed = true; // Back to the anti-aliasing without SR until SR is picked again
            return;
         }
         game_device_data->sr_output_recreated = true;
      }

      const SR::SettingsData settings_data = {
         .output_width = scene_desc.Width,
         .output_height = scene_desc.Height,
         .render_width = scene_desc.Width,
         .render_height = scene_desc.Height,
         .hdr = true, // Linear, scene referred, not pre-exposed
         .inverted_depth = true,
         // Render pixels, previous minus current, jitter removed (see the velocity shaders)
         .mvs_jittered = false,
         // DLSS's own (DLSS-Best-Practices EXP-4), and Luma TAA's. FSR's clips highlights, so it gets the tonemap's exposure below.
         .auto_exposure = sr.type != SR::Type::FSR,
         .render_preset = dlss_render_preset,
      };
      auto& sr_implementation = *sr.implementation;
      sr_implementation.UpdateSettings(sr_instance_data, native_device_context, settings_data);

      // The jitter of the frame the render thread draws; none (still a valid input) if the hook didn't run for it
      const std::optional<JitterRecord> render_frame_jitter = FindRenderFrameJitter();
      const JitterRecord jitter = render_frame_jitter.value_or(JitterRecord{});
      if (render_frame_jitter)
      {
         game_device_data->camera = *render_frame_jitter;
      }
      const JitterRecord& camera = game_device_data->camera;
      SR::SuperResolutionImpl::DrawData draw_data = {
         .reset = device_data->force_reset_sr || game_device_data->sr_output_recreated,
         .output_recreated = game_device_data->sr_output_recreated,
         .output_color = device_data->sr_output_color.get(),
         .source_color = scene.get(),
         .motion_vectors = game_device_data->motion_vectors.texture.get(),
         .depth_buffer = depth.get(),
         .render_width = scene_desc.Width,
         .render_height = scene_desc.Height,
         // As applied to the projection (pixels, +y down)
         .jitter_x = jitter.x * (g_sr_flip_jitter_x ? -1.f : 1.f),
         .jitter_y = jitter.y * (g_sr_flip_jitter_y ? -1.f : 1.f),
         .vert_fov = (camera.tan_half_fov_y > 0.f ? 2.f * std::atan(camera.tan_half_fov_y) : (60.f * float(M_PI) / 180.f)), // FSR fails without it
         .frame_index = cb_luma_global_settings.FrameIndex,
      };
      if (camera.near_plane > 0.f && camera.far_plane > camera.near_plane)
      {
         draw_data.near_plane = camera.near_plane;
         draw_data.far_plane = camera.far_plane;
      }
      if (game_device_data->reactive_opaque_scene_copied && UsesReactiveMask(*device_data) && DrawReactiveMask(native_device, native_device_context, cmd_list_data, device_data, game_device_data, scene_srv, scene_size))
      {
         draw_data.bias_mask = game_device_data->reactive_mask.texture.get();
         draw_data.transparency_alpha = game_device_data->tc_mask.texture.get();
      }
      // FSR's exposure is the tonemap's own multiplier (FSR-Best-Practices FIN-4, see "Luma_SO_SRExposure.hlsl")
      const bool fsr_exposure = sr.type == SR::Type::FSR && game_device_data->exposure_buffer_srv;
      if (fsr_exposure && EnsureTextureViews(native_device, uint2{1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data->sr_exposure))
      {
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (auto* const sr_exposure_cs = FindShader(device_data->native_compute_shaders, shader_hash_SRExposure))
         {
            ID3D11ShaderResourceView* const srv = game_device_data->exposure_buffer_srv.get();
            DispatchCompute(native_device_context, *device_data, sr_exposure_cs, {game_device_data->sr_exposure.uav.get()}, {&srv, 1}, uint2{1, 1}, [&]()
               { SetLumaConstantBuffers(native_device_context, *cmd_list_data, *device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaSettings); });
            draw_data.exposure = game_device_data->sr_exposure.texture.get();
         }
      }

      // NGX and FFX don't restore the state they touch
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data->uav_max_count);
      compute_state.Cache(native_device_context, device_data->uav_max_count);
      game_device_data->sr_tried = true;
      const bool drawn = sr_implementation.Draw(sr_instance_data, native_device_context, draw_data);
      // Luma TAA passes the color through while its shaders compile
      const bool upscaled = drawn && sr_implementation.IsReady(sr_instance_data);
      // The bloom's opaque/alpha split compares the scene with the jittered mid-forward copy. Fed SR's output, the anti-aliased edges
      // would leak into the alpha bloom and shimmer with the jitter, so those passes read the scene before SR, as in vanilla.
      if (com_ptr<ID3D11Texture2D> exposure_downsample; upscaled && split_bloom && game_device_data->exposure_downsample && SUCCEEDED(game_device_data->exposure_downsample->QueryInterface(&exposure_downsample)))
      {
         D3D11_TEXTURE2D_DESC exposure_downsample_desc;
         exposure_downsample->GetDesc(&exposure_downsample_desc);
         const uint2 size = {exposure_downsample_desc.Width, exposure_downsample_desc.Height};
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         auto* const scale_vs = FindShader(device_data->native_vertex_shaders, CompileTimeStringHash("Scale VS"));
         auto* const scale_ps = FindShader(device_data->native_pixel_shaders, CompileTimeStringHash("Scale PS"));
         if (scale_vs && scale_ps && EnsureTextureViews(native_device, size, DXGI_FORMAT_R11G11B10_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data->bloom_split_scene))
         {
            native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 0, nullptr, nullptr);
            DrawCustomPixelShader(native_device_context, device_data->default_depth_stencil_state.get(), device_data->default_blend_state.get(), device_data->sampler_state_linear.get(), scale_vs, scale_ps, scene_srv, game_device_data->bloom_split_scene.rtv.get(), size.x, size.y);
            game_device_data->bloom_split_scene_frame = cb_luma_global_settings.FrameIndex;
         }
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
      if (!drawn)
      {
         device_data->sr_suppressed = true;
         return;
      }
      if (!upscaled)
         return;
      native_device_context->CopyResource(scene.get(), device_data->sr_output_color.get());
      game_device_data->sr_output_recreated = false;
      device_data->has_drawn_sr = true;
   }

   // Sharpens the tonemap's output (t6 of the copy onto the swapchain) with RCAS into a texture, which the copy then reads instead
   static void DrawRCASOnSwapchainCopy(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData* device_data, SunsetOverdriveGameDeviceData* game_device_data)
   {
      com_ptr<ID3D11ShaderResourceView> source_srv;
      native_device_context->PSGetShaderResources(6, 1, &source_srv);
      if (!source_srv)
         return;
      D3D11_SHADER_RESOURCE_VIEW_DESC source_srv_desc;
      source_srv->GetDesc(&source_srv_desc);
      const uint2 size = GetViewTextureSize(source_srv.get());
      if (source_srv_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || size.x == 0 || size.y == 0)
         return;

      // "DrawRCAS()" looks its shaders up with ".at()": a shader reload must not release them meanwhile
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!PrepareRCAS(native_device, *device_data))
         return;
      // The source's view format, so the copy reads the same encoding
      if (!EnsureTextureViews(native_device, size, source_srv_desc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data->rcas_output))
         return;
      DrawRCAS(native_device_context, *device_data, source_srv.get(), game_device_data->rcas_output.rtv.get(), g_rcas_sharpness);
      ID3D11ShaderResourceView* const rcas_srv = game_device_data->rcas_output.srv.get();
      native_device_context->PSSetShaderResources(6, 1, &rcas_srv);
   }

   // Core's SMAA in place of the game's blend draw: it reads the blend's color input (t5) and writes the blend's target. Returns false
   // when an input or a shader is missing.
   static bool DrawSMAAInPlaceOfBlend(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData* cmd_list_data, DeviceData* device_data, SunsetOverdriveGameDeviceData* game_device_data)
   {
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      com_ptr<ID3D11ShaderResourceView> color_srv;
      native_device_context->PSGetShaderResources(5, 1, &color_srv);
      if (!rtv || !color_srv)
         return false;
      const uint2 size = GetViewTextureSize(color_srv.get());
      if (size != GetViewTextureSize(rtv.get()) || size.x == 0 || size.y == 0)
         return false;

      // Held through SMAA so a shader reload cannot release them mid-use; "DrawSMAA" looks its shaders up with "at"
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!HasSMAAShaders(*device_data))
         return false;
      game_device_data->smaa_last_frame = cb_luma_global_settings.FrameIndex;

      // Predication from this frame's scene depth at the same size; without it plain ULTRA
      const bool predication = game_device_data->depth_srv && GetViewTextureSize(game_device_data->depth_srv.get()) == size && HasShaders(device_data->native_compute_shaders, shader_hash_SmaaPredication) &&
                               EnsureTextureViews(native_device, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data->smaa_predication);

      if (predication)
      {
         // Unbind the render targets: were the depth still bound as the DSV, D3D11 would silently null its SRV in the predication pass
         com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         ID3D11ShaderResourceView* const raw_depth_srv = game_device_data->depth_srv.get();
         DispatchCompute(native_device_context, *device_data, device_data->native_compute_shaders.at(shader_hash_SmaaPredication).get(), {game_device_data->smaa_predication.uav.get()}, {&raw_depth_srv, 1}, uint2{(size.x + 7) / 8, (size.y + 7) / 8});
         native_device_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, reinterpret_cast<ID3D11RenderTargetView* const*>(&rtvs[0]), dsv.get());
      }

      // SMAA T2x draws SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the blend's
      // target. It needs this frame's motion vectors at the same size. Without them this frame is SMAA 1x, which the game's own resolve
      // or copy then carries on.
      auto* const copy_vs = FindShader(device_data->native_vertex_shaders, shader_hash_CopyVS);
      auto* const t2x_weights_ps = FindShader(device_data->native_pixel_shaders, shader_hash_SmaaT2xWeights);
      auto* const t2x_blend_ps = FindShader(device_data->native_pixel_shaders, shader_hash_SmaaT2xBlend);
      auto* const t2x_resolve_ps = FindShader(device_data->native_pixel_shaders, shader_hash_SmaaT2xResolve);
      bool t2x = game_device_data->t2x_active && game_device_data->motion_vectors_drawn && GetViewTextureSize(game_device_data->motion_vectors.srv.get()) == size && copy_vs && t2x_weights_ps && t2x_blend_ps && t2x_resolve_ps;
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      auto& t2x_frames = game_device_data->t2x_frames;
      bool t2x_history = t2x_frames.HasHistory(frame_index);
      t2x = t2x && t2x_frames.Ensure(native_device, size, &t2x_history);
      // The area texture subsamples of the jitter phase the frame was drawn with (see "JitterDetour"), 0 if it didn't jitter
      float subsample_indices = 0.f;
      if (t2x)
      {
         if (const std::optional<JitterRecord> jitter = FindRenderFrameJitter(); jitter && jitter->x != 0.f)
         {
            subsample_indices = SMAAT2xFrames::SubsampleIndices(jitter->x < 0.f ? 0 : 1);
         }
      }

      // The SMAA shaders read the target size, the predication scale and T2x's subsample indices from the Luma data (the render
      // resolution isn't the swapchain's)
      SetLumaConstantBuffers(native_device_context, *cmd_list_data, *device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, *cmd_list_data, *device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData, size.x, size.y, (predication ? 2.f : 1.f), subsample_indices);
      // The neighborhood blend reads the gamma input too and filters it in linear light itself (see "SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR")
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weights_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = game_device_data->motion_vectors.srv.get()};
      DrawSMAA(native_device, native_device_context, *device_data, (t2x ? t2x_frames.rtvs[frame_index & 1].get() : rtv.get()), color_srv.get(), color_srv.get(), (predication ? game_device_data->smaa_predication.srv.get() : nullptr), nullptr, (t2x ? &t2x_passes : nullptr));
      if (t2x)
      {
         DrawStateStack<DrawStateStackType::FullGraphics> resolve_state;
         resolve_state.Cache(native_device_context, device_data->uav_max_count);
         t2x_frames.Resolve(native_device_context, *device_data, copy_vs, t2x_resolve_ps, game_device_data->motion_vectors.srv.get(), rtv.get(), size, device_data->default_blend_state.get(), t2x_history, frame_index);
         resolve_state.Restore(native_device_context);
      }
      return true;
   }

   // Draws a plain copy of the bound t5 into the bound target, in place of the draw. We use it for the game's T2x resolve after ours,
   // where t5 is the blend's temp that ours wrote, and for the game's blend when its edges and weights were skipped but ours couldn't
   // draw. There t5 is a copy of the target with SMAA 1x, or with T2x the tonemap's output, which the game's resolve or copy carries on.
   static bool DrawColorInputCopy(ID3D11DeviceContext* native_device_context, const DeviceData& device_data)
   {
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      com_ptr<ID3D11ShaderResourceView> srv;
      native_device_context->PSGetShaderResources(5, 1, &srv);
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, shader_hash_CopyVS);
      auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
      const uint2 size = GetViewTextureSize(rtv.get());
      if (!rtv || !srv || !copy_vs || !copy_ps || size != GetViewTextureSize(srv.get()))
         return false;
      DrawStateStack<DrawStateStackType::FullGraphics> state;
      state.Cache(native_device_context, device_data.uav_max_count);
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, copy_ps, srv.get(), rtv.get(), size.x, size.y);
      state.Restore(native_device_context);
      return true;
   }

   // The XeGTAO passes are compiled. The caller holds "s_mutex_shader_objects".
   static bool HasXeGTAOShaders(const DeviceData& device_data)
   {
      return HasShaders(device_data.native_compute_shaders, shader_hash_GTAOPrefilter, shader_hash_GTAOMain, shader_hash_GTAODenoise1, shader_hash_GTAODenoise2);
   }

   // XeGTAO right before the deferred lighting draw, on its inputs (t0 linear view depth, t1 world normals, b0 this frame's camera):
   // prefilter, main pass and two denoisers, the last one writing the lighting's t32 (the game's SSAO texture) through a UAV. Returns
   // false, and the SSAO keeps its previous content, when an input, a shader or the scratch is missing.
   static bool RunXeGTAO(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData* cmd_list_data, DeviceData* device_data, SunsetOverdriveGameDeviceData* game_device_data)
   {
      // Held through the dispatches so a shader reload cannot release them mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const auto& shaders = device_data->native_compute_shaders;
      if (!HasXeGTAOShaders(*device_data))
         return false;
      // GT-VBAO falls back to XeGTAO's main pass when its shader is missing
      const bool gtvbao = g_gtvbao_enable && HasShaders(shaders, shader_hash_GTVBAOMain);

      com_ptr<ID3D11ShaderResourceView> srvs[2]; // Depth, normals
      native_device_context->PSGetShaderResources(0, 2, &srvs[0]);
      com_ptr<ID3D11ShaderResourceView> ssao_srv;
      native_device_context->PSGetShaderResources(AO_BUFFER_SLOT, 1, &ssao_srv);
      com_ptr<ID3D11Buffer> camera_cb;
      native_device_context->PSGetConstantBuffers(MULTI_PER_VIEWPORT_CB_SLOT, 1, &camera_cb);
      if (!srvs[0] || !srvs[1] || !ssao_srv || !camera_cb)
         return false;
      D3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc;
      srvs[0]->GetDesc(&depth_srv_desc);
      D3D11_SHADER_RESOURCE_VIEW_DESC ssao_srv_desc;
      ssao_srv->GetDesc(&ssao_srv_desc);
      const uint2 size = GetViewTextureSize(ssao_srv.get());
      // The shader's output type is UNORM (see "XE_GTAO_FINAL_OUTPUT_TYPE")
      if (depth_srv_desc.Format != DXGI_FORMAT_R32_FLOAT || ssao_srv_desc.Format != DXGI_FORMAT_R8_UNORM || size.x == 0 || size.y == 0 || GetViewTextureSize(srvs[0].get()) != size || GetViewTextureSize(srvs[1].get()) != size)
         return false;

      auto& scratch = game_device_data->gtao_scratch;
      if (GetViewTextureSize(scratch.depth_mips_srv.get()) != size)
      {
         scratch = {};
         const D3D11_TEXTURE2D_DESC desc = {.Width = size.x, .Height = size.y, .MipLevels = UINT(scratch.depth_mip_uavs.size()), .ArraySize = 1, .Format = DXGI_FORMAT_R32_FLOAT, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
         bool created = SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &scratch.depth_mips)) && SUCCEEDED(native_device->CreateShaderResourceView(scratch.depth_mips.get(), nullptr, &scratch.depth_mips_srv));
         for (UINT mip = 0; created && mip < desc.MipLevels; mip++)
         {
            const D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {.Format = desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = {.MipSlice = mip}};
            created = SUCCEEDED(native_device->CreateUnorderedAccessView(scratch.depth_mips.get(), &uav_desc, &scratch.depth_mip_uavs[mip]));
         }
         for (TextureViews& working : scratch.working)
         {
            created = created && EnsureTextureViews(native_device, size, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &working);
         }
         if (!created)
         {
            scratch = {};
            return false;
         }
      }
      game_device_data->gtao_last_frame = cb_luma_global_settings.FrameIndex; // In use, even if this run fails below
      // The vanilla final upsample writes the SSAO texture as a UAV, so it has the bind flag
      com_ptr<ID3D11Resource> ssao_texture;
      ssao_srv->GetResource(&ssao_texture);
      com_ptr<ID3D11Resource> uav_texture;
      if (scratch.ssao_uav)
      {
         scratch.ssao_uav->GetResource(&uav_texture);
      }
      if (uav_texture != ssao_texture)
      {
         scratch.ssao_uav = nullptr;
         const D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {.Format = DXGI_FORMAT_R8_UNORM, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D};
         if (FAILED(native_device->CreateUnorderedAccessView(ssao_texture.get(), &uav_desc, &scratch.ssao_uav)))
            return false;
      }

      {
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         compute_state.Cache(native_device_context, device_data->uav_max_count);
         ID3D11Buffer* const camera_cb_ptr = camera_cb.get();
         native_device_context->CSSetConstantBuffers(MULTI_PER_VIEWPORT_CB_SLOT, 1, &camera_cb_ptr);
         // The noise pattern cycles only when SR accumulates (DLAA, FSR, XeSS, Luma TAA), otherwise it would boil. SMAA T2x's two frame
         // blend counts as none (SMAA-T2X-7).
         const uint32_t noise_index = (game_device_data->sr_active ? (cb_luma_global_settings.FrameIndex % 64) : 0);
         SetLumaConstantBuffers(native_device_context, *cmd_list_data, *device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, *cmd_list_data, *device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, noise_index, uint32_t(g_gtao_debug_view), (gtvbao ? g_gtvbao_final_value_power : g_gtao_final_value_power), g_gtao_radius_override);
         ID3D11SamplerState* const point_sampler = device_data->sampler_state_point.get();
         native_device_context->CSSetSamplers(0, 1, &point_sampler);

         // Each pass binds its destination UAV before its source SRVs: D3D11 otherwise nulls an SRV that still aliases the previous pass's
         // bound UAV
         ID3D11ShaderResourceView* const null_srvs[4] = {};
         ID3D11UnorderedAccessView* const null_uavs[5] = {};
         const auto pass = [&](uint32_t shader_hash, std::initializer_list<ID3D11UnorderedAccessView*> pass_uavs, std::initializer_list<ID3D11ShaderResourceView*> pass_srvs, UINT groups_x, UINT groups_y)
         {
            native_device_context->CSSetShaderResources(0, ARRAYSIZE(null_srvs), null_srvs);
            native_device_context->CSSetUnorderedAccessViews(0, UINT(pass_uavs.size()), pass_uavs.begin(), nullptr);
            native_device_context->CSSetShaderResources(0, UINT(pass_srvs.size()), pass_srvs.begin());
            native_device_context->CSSetShader(shaders.at(shader_hash).get(), nullptr, 0);
            native_device_context->Dispatch(groups_x, groups_y, 1);
            native_device_context->CSSetUnorderedAccessViews(0, UINT(pass_uavs.size()), null_uavs, nullptr);
         };
         const auto& mip_uavs = scratch.depth_mip_uavs;
         pass(shader_hash_GTAOPrefilter, {mip_uavs[0].get(), mip_uavs[1].get(), mip_uavs[2].get(), mip_uavs[3].get(), mip_uavs[4].get()}, {srvs[0].get()}, (size.x + 15) / 16, (size.y + 15) / 16);
         pass((gtvbao ? shader_hash_GTVBAOMain : shader_hash_GTAOMain), {scratch.working[0].uav.get()}, {scratch.depth_mips_srv.get(), srvs[1].get()}, (size.x + 7) / 8, (size.y + 7) / 8);
         // The AO history while SR accumulates (the noise cycles only then): the main pass's AO blended with the last frame's, reprojected
         // with SR's motion vectors, into working 1. Both denoisers still run after it.
         constexpr UINT history_bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
         const bool temporal = game_device_data->sr_active && g_gtao_history_weight > 0.f && game_device_data->motion_vectors_drawn && game_device_data->motion_blur_velocity_cb_copied && GetViewTextureSize(game_device_data->motion_vectors.srv.get()) == size && HasShaders(shaders, shader_hash_GTAOTemporal) && EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16_FLOAT, history_bind_flags, &scratch.history[0]) && EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16_FLOAT, history_bind_flags, &scratch.history[1]);
         UINT denoise_source = 0;
         if (temporal)
         {
            const bool history_valid = scratch.history_frame + 1 == cb_luma_global_settings.FrameIndex && !device_data->force_reset_sr;
            // "LumaGTAOTemporal": the shader reads only HistoryWeightRT, the camera comes from b2 (see "XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z")
            std::array<float, 20> temporal_constants = {};
            temporal_constants[18] = (history_valid ? g_gtao_history_weight : 0.f);
            if (PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(scratch.temporal_cb), temporal_constants.data(), sizeof(temporal_constants)))
            {
               ID3D11Buffer* const velocity_cb = game_device_data->motion_blur_velocity_cb.get();
               ID3D11Buffer* const temporal_cb = scratch.temporal_cb.get();
               native_device_context->CSSetConstantBuffers(MOTION_BLUR_VELOCITY_CB_SLOT, 1, &velocity_cb);
               native_device_context->CSSetConstantBuffers(GTAO_TEMPORAL_CB_SLOT, 1, &temporal_cb);
               const uint32_t previous = scratch.history_index, next = previous ^ 1u;
               pass(shader_hash_GTAOTemporal, {scratch.working[1].uav.get(), scratch.history[next].uav.get()}, {scratch.working[0].srv.get(), scratch.history[previous].srv.get(), game_device_data->motion_vectors.srv.get(), srvs[0].get()}, (size.x + 7) / 8, (size.y + 7) / 8);
               scratch.history_index = next;
               scratch.history_frame = cb_luma_global_settings.FrameIndex;
               game_device_data->gtao_history_blended_this_frame = history_valid;
               denoise_source = 1;
            }
         }
         pass(shader_hash_GTAODenoise1, {scratch.working[denoise_source ^ 1].uav.get()}, {scratch.working[denoise_source].srv.get()}, (size.x + 15) / 16, (size.y + 7) / 8);
         pass(shader_hash_GTAODenoise2, {scratch.ssao_uav.get()}, {scratch.working[denoise_source ^ 1].srv.get()}, (size.x + 15) / 16, (size.y + 7) / 8);
#if DEVELOPMENT
         QueueInjectedPassTrace(native_device_context, (gtvbao ? "Luma GT-VBAO" : "Luma XeGTAO"), scratch.ssao_uav.get());
#endif
         compute_state.Restore(native_device_context);
      }

      // Binding the SSAO as a UAV unbound it from the lighting's t32
      ID3D11ShaderResourceView* const ssao_srv_ptr = ssao_srv.get();
      native_device_context->PSSetShaderResources(AO_BUFFER_SLOT, 1, &ssao_srv_ptr);
      return true;
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (original_shader_hashes.Contains(shader_hash_AverageLumAccum, reshade::api::shader_stage::compute))
      {
         game_device_data.exposure_downsample = nullptr;
         com_ptr<ID3D11ShaderResourceView> srv;
         native_device_context->CSGetShaderResources(5, 1, &srv);
         if (srv)
         {
            srv->GetResource(&game_device_data.exposure_downsample);
         }
         return DrawOrDispatchOverrideType::None;
      }
      // The game's SMAA edges and weights aren't needed while Core's SMAA replaces its blend (which turns into a copy should ours fail)
      if (original_shader_hashes.Contains(shader_hash_SmaaFindEdges, reshade::api::shader_stage::compute) || original_shader_hashes.Contains(shader_hash_SmaaComputeWeights, reshade::api::shader_stage::compute))
      {
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (!g_smaa_enable || !HasSMAAShaders(device_data))
            return DrawOrDispatchOverrideType::None;
         game_device_data.smaa_compute_skipped_frame = cb_luma_global_settings.FrameIndex;
         return DrawOrDispatchOverrideType::Skip;
      }
      // XeGTAO writes the SSAO chain's only output at the lighting draw. While it works, the chain is skipped.
      if ((stages & reshade::api::shader_stage::compute) == reshade::api::shader_stage::compute)
      {
         const auto is_compute_shader = [&](uint32_t hash)
         { return original_shader_hashes.Contains(hash, reshade::api::shader_stage::compute); };
         if (is_compute_shader(shader_hash_SsaoDepthDownsample))
         {
            game_device_data.ssao_chain_ran_this_frame = true;
         }
         if (g_gtao_enable && game_device_data.gtao_succeeded && std::any_of(std::begin(shader_hashes_Ssao), std::end(shader_hashes_Ssao), is_compute_shader))
         {
            // Only while XeGTAO can still run at the lighting: a shader reload would otherwise leave the previous frame's AO
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            if (HasXeGTAOShaders(device_data))
               return DrawOrDispatchOverrideType::Skip;
         }
         return DrawOrDispatchOverrideType::None;
      }
      if ((stages & reshade::api::shader_stage::pixel) != reshade::api::shader_stage::pixel)
         return DrawOrDispatchOverrideType::None;
      const auto is_pixel_shader = [&](uint32_t hash)
      { return original_shader_hashes.Contains(hash, reshade::api::shader_stage::pixel); };
      const auto render_target_resource = [&]()
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         com_ptr<ID3D11Resource> resource;
         if (rtv)
         {
            rtv->GetResource(&resource);
         }
         return resource;
      };
      const auto targets_back_buffer = [&]()
      {
         const com_ptr<ID3D11Resource> resource = render_target_resource();
         const std::shared_lock lock(device_data.mutex);
         return resource && device_data.back_buffers.contains(reinterpret_cast<uint64_t>(resource.get()));
      };

      if (is_pixel_shader(shader_hash_CameraVelocity))
      {
         game_device_data.depth_srv = nullptr;
         native_device_context->PSGetShaderResources(0, 1, &game_device_data.depth_srv);
      }
      // Once per frame, and only when the game's SSAO is on
      if (is_pixel_shader(shader_hash_ApplyLightLinkedList) && g_gtao_enable && game_device_data.ssao_chain_ran_this_frame && !std::exchange(game_device_data.gtao_tried_this_frame, true))
      {
         game_device_data.gtao_succeeded = native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && RunXeGTAO(native_device, native_device_context, &cmd_list_data, &device_data, &game_device_data);
         updated_cbuffers = true;
         return DrawOrDispatchOverrideType::None;
      }
      if (g_smaa_enable && is_pixel_shader(shader_hash_SmaaApplyBlend))
      {
         if (DrawSMAAInPlaceOfBlend(native_device, native_device_context, &cmd_list_data, &device_data, &game_device_data))
         {
            updated_cbuffers = true;
            return DrawOrDispatchOverrideType::Replaced;
         }
         if (game_device_data.smaa_compute_skipped_frame == cb_luma_global_settings.FrameIndex && DrawColorInputCopy(native_device_context, device_data))
            return DrawOrDispatchOverrideType::Replaced;
      }
      if (game_device_data.t2x_frames.frame == cb_luma_global_settings.FrameIndex && is_pixel_shader(shader_hash_SmaaResolveReproj) && DrawColorInputCopy(native_device_context, device_data))
         return DrawOrDispatchOverrideType::Replaced;
      // The swaying G-buffer draws add their wind motion for SR and SMAA T2x, on whichever context records them
      if ((game_device_data.sr_active || game_device_data.t2x_active) && g_wind_motion)
      {
         const uint32_t vertex_shader_hash = original_shader_hashes.vertex_shaders[0];
         const bool thin_line = shader_hashes_WindThinLineVS.Contains(vertex_shader_hash, reshade::api::shader_stage::vertex);
         if (thin_line || shader_hashes_WindVS.Contains(vertex_shader_hash, reshade::api::shader_stage::vertex))
            return DrawWithWindMotion(native_device_context, device_data, &game_device_data, original_draw_dispatch_func, thin_line);
      }
      // The velocity passes add the motion vectors for SR and SMAA T2x
      const bool motion_vectors = (game_device_data.sr_active || game_device_data.t2x_active) && native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
      if (motion_vectors && is_pixel_shader(shader_hash_CameraVelocity))
         return DrawVelocityWithMotionVectors(native_device, native_device_context, &game_device_data, original_draw_dispatch_func, true);
      if (motion_vectors && is_pixel_shader(shader_hash_ObjectVelocity))
         return DrawVelocityWithMotionVectors(native_device, native_device_context, &game_device_data, original_draw_dispatch_func, false);
      const bool is_tonemap = shader_hashes_ToneMap.Contains(original_shader_hashes.pixel_shaders[0], reshade::api::shader_stage::pixel);
      if (is_tonemap)
      {
         game_device_data.exposure_buffer_srv = nullptr;
         native_device_context->PSGetShaderResources(7, 1, &game_device_data.exposure_buffer_srv);
      }
      if (game_device_data.sr_active && motion_vectors && !game_device_data.sr_tried && !device_data.sr_suppressed)
      {
         UINT scene_slot = 0;
         const bool needs_reactive_copy = !game_device_data.reactive_opaque_scene_copied && UsesReactiveMask(device_data);
         if (is_pixel_shader(shader_hash_MotionBlurDownsampleColor))
         {
            scene_slot = 5;
         }
         else if (is_pixel_shader(shader_hash_OcclCoverDropouts))
         {
            // The copy comes after its draw, from its target (the scene)
            if (needs_reactive_copy && original_draw_dispatch_func && *original_draw_dispatch_func)
            {
               (*original_draw_dispatch_func)();
               CopyReactiveOpaqueScene(native_device, native_device_context, render_target_resource().get(), &game_device_data);
               return DrawOrDispatchOverrideType::Replaced;
            }
         }
         else if (is_pixel_shader(shader_hash_Tex))
         {
            // A generic copy: the exposure downsample by its target, else the mid-forward copy (the reactive mask's fallback "before")
            if (game_device_data.exposure_downsample && render_target_resource() == game_device_data.exposure_downsample)
            {
               scene_slot = 5;
            }
            else if (needs_reactive_copy)
            {
               com_ptr<ID3D11ShaderResourceView> scene_srv;
               native_device_context->PSGetShaderResources(5, 1, &scene_srv);
               com_ptr<ID3D11Resource> scene;
               if (scene_srv)
               {
                  scene_srv->GetResource(&scene);
               }
               CopyReactiveOpaqueScene(native_device, native_device_context, scene.get(), &game_device_data);
            }
         }
         else if (is_tonemap)
         {
            scene_slot = 6;
         }
         if (scene_slot != 0)
         {
            com_ptr<ID3D11ShaderResourceView> scene_srv;
            native_device_context->PSGetShaderResources(scene_slot, 1, &scene_srv);
            DrawSR(native_device, native_device_context, &cmd_list_data, &device_data, &game_device_data, scene_srv.get(), !is_tonemap);
         }
      }
      const bool is_bloom_split_pass = game_device_data.bloom_split_scene_frame == cb_luma_global_settings.FrameIndex && (is_pixel_shader(shader_hash_BrightPassOpaque) || is_pixel_shader(shader_hash_BrightPassAlpha));
      if (is_bloom_split_pass && original_draw_dispatch_func && *original_draw_dispatch_func)
      {
         com_ptr<ID3D11ShaderResourceView> scene_srv;
         native_device_context->PSGetShaderResources(5, 1, &scene_srv);
         if (GetViewTextureSize(scene_srv.get()) == GetViewTextureSize(game_device_data.bloom_split_scene.srv.get()))
         {
            ID3D11ShaderResourceView* const split_scene_srv = game_device_data.bloom_split_scene.srv.get();
            native_device_context->PSSetShaderResources(5, 1, &split_scene_srv);
            (*original_draw_dispatch_func)();
            ID3D11ShaderResourceView* const original_scene_srv = scene_srv.get();
            native_device_context->PSSetShaderResources(5, 1, &original_scene_srv);
            return DrawOrDispatchOverrideType::Replaced;
         }
      }
      if (is_tonemap)
      {
         device_data.has_drawn_main_post_processing = true;
         return DrawOrDispatchOverrideType::None;
      }
      // Videos: AutoHDR only onto the swapchain (LumaData.CustomData1), never skipped by Hide Gameplay UI
      if (shader_hashes_Video.Contains(original_shader_hashes.pixel_shaders[0], reshade::api::shader_stage::pixel))
      {
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, (targets_back_buffer() ? 1 : 0));
         updated_cbuffers = true;
         return DrawOrDispatchOverrideType::None;
      }
      if (!device_data.has_drawn_main_post_processing)
         return DrawOrDispatchOverrideType::None;
      const bool is_copy = is_pixel_shader(shader_hash_CopyBuffer);
      if ((!is_copy && !g_hide_ui) || !targets_back_buffer())
         return DrawOrDispatchOverrideType::None;

      // The scene lands on the swapchain: sharpened after SR or our SMAA, and flagged so the copy dithers it once (LumaData.CustomData1)
      if (is_copy)
      {
         if ((device_data.has_drawn_sr || game_device_data.smaa_last_frame == cb_luma_global_settings.FrameIndex) && g_rcas_sharpness > 0.f)
         {
            DrawRCASOnSwapchainCopy(native_device, native_device_context, &device_data, &game_device_data);
         }
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, 1);
         updated_cbuffers = true;
         return DrawOrDispatchOverrideType::None;
      }

      // Everything drawn onto the swapchain after the scene copy is Scaleform UI (HUD, menus, prompts)
      return DrawOrDispatchOverrideType::Skip;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // Hooked once, at the first present, by which the game code is unpacked
      static bool hooks_attempted = false;
      if (!std::exchange(hooks_attempted, true))
      {
         auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
         // All null for another build, or before the code is unpacked
         const auto find_game_addresses = [base]() -> GameAddresses
         {
            const auto* const nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
            using System::ANY;
            // cmp [rip+?], 2; mov rax, [rcx+0x1160]
            constexpr std::array<System::BytePattern, 14> jitter_prologue = {{0x83, 0x3D, ANY, ANY, ANY, ANY, 0x02, 0x48, 0x8B, 0x81, 0x60, 0x11, 0x00, 0x00}};
            uint8_t* const jitter = base + 0x1886EC0;
            // sub rsp, 0x48; movaps xmm0, [rip+?]; mov edx, 5; mov rax, [rcx+8]
            constexpr std::array<System::BytePattern, 20> frame_params_prologue = {{0x48, 0x83, 0xEC, 0x48, 0x0F, 0x28, 0x05, ANY, ANY, ANY, ANY, 0xBA, 0x05, 0x00, 0x00, 0x00, 0x48, 0x8B, 0x41, 0x08}};
            uint8_t* const frame_params = base + 0x1895020;
            // mov eax, [rcx+8]; shr eax, 4; not eax; and eax, 1; ret (FILE_ATTRIBUTE_DIRECTORY clear)
            constexpr std::array<System::BytePattern, 12> save_entry_is_file_code = {{0x8B, 0x41, 0x08, 0xC1, 0xE8, 0x04, 0xF7, 0xD0, 0x83, 0xE0, 0x01, 0xC3}};
            uint8_t* const save_entry_is_file = base + 0x1E68240;
            const auto matches = [](const uint8_t* code, std::span<const System::BytePattern> prologue)
            { return !System::ScanMemoryForPattern(reinterpret_cast<const std::byte*>(code), prologue.size(), prologue, true).empty(); };
            if (nt_headers->FileHeader.TimeDateStamp != 0x5C096926 || !matches(jitter, jitter_prologue) || !matches(frame_params, frame_params_prologue) || !matches(save_entry_is_file, save_entry_is_file_code))
               return {};
            return {
               .jitter = jitter,
               .frame_params = frame_params,
               .game_frame = reinterpret_cast<const int32_t*>(base + 0x427CEB0),
               .render_frame = reinterpret_cast<const int32_t*>(base + 0x42AF3A4),
               .render_aa_option = reinterpret_cast<int32_t*>(base + 0x42AF340),
               .debug_render_mode = reinterpret_cast<const int32_t*>(base + 0x42AEB64),
               .skip_smaa = base + 0x42AEC60,
               .shared_render_buffers = base + 0x42AFFC0,
               .save_entry_is_file = save_entry_is_file,
            };
         };
         if (const GameAddresses addresses = find_game_addresses(); addresses.jitter && InitializeMinHook())
         {
            game_addresses = addresses;
            const auto install = [](uint8_t* target, void* detour, void** original)
            {
               if (MH_CreateHook(target, detour, original) != MH_OK || MH_EnableHook(target) != MH_OK)
               {
                  *original = nullptr;
               }
            };
            install(addresses.jitter, reinterpret_cast<void*>(&JitterDetour), reinterpret_cast<void**>(&jitter_original));
            install(addresses.frame_params, reinterpret_cast<void*>(&FrameParamsDetour), reinterpret_cast<void**>(&frame_params_original));
            install(addresses.save_entry_is_file, reinterpret_cast<void*>(&SaveEntryIsFileDetour), reinterpret_cast<void**>(&save_entry_is_file_original));

            // The object velocity pass skips far, small or slow objects (its per object score, 0x190AD20, fades them out for the motion
            // blur), so they have no motion vectors: zero the two distance terms of the score (mulss xmm1, 0.004 and mulss xmm0, 0.1
            // -> xorps, nop), which keeps every moving object at full weight. Only over the exact vanilla bytes (rip-relative operands
            // included), so another build or an addon reload (already patched) leaves the code alone.
            const auto patch = [](uint8_t* code, std::span<const uint8_t, 8> vanilla, std::span<const uint8_t, 8> patched)
            {
               if (std::memcmp(code, vanilla.data(), vanilla.size()) == 0)
               {
                  System::PatchMemory(code, patched.data(), patched.size());
               }
            };
            constexpr uint8_t mulss_xmm1_distance[] = {0xF3, 0x0F, 0x59, 0x0D, 0x74, 0x80, 0xFE, 0x00}; // mulss xmm1, [0.004]
            constexpr uint8_t mulss_xmm0_size[] = {0xF3, 0x0F, 0x59, 0x05, 0xE5, 0x98, 0xB3, 0x00};     // mulss xmm0, [0.1]
            constexpr uint8_t zero_xmm1[] = {0x0F, 0x57, 0xC9, 0x0F, 0x1F, 0x44, 0x00, 0x00};
            constexpr uint8_t zero_xmm0[] = {0x0F, 0x57, 0xC0, 0x0F, 0x1F, 0x44, 0x00, 0x00};
            patch(base + 0x190BA30, mulss_xmm1_distance, zero_xmm1);
            patch(base + 0x190BA63, mulss_xmm0_size, zero_xmm0);
         }
         if (!jitter_original || !frame_params_original)
         {
            sr_game_tooltip = "Unsupported game executable version: Super Resolution can't engage.\n";
         }
      }

#if DEVELOPMENT
      g_ssao_chain_last_frame = game_device_data.ssao_chain_ran_this_frame;
      g_gtao_ran_last_frame = game_device_data.gtao_tried_this_frame && game_device_data.gtao_succeeded;
      g_gtao_history_used_last_frame = game_device_data.gtao_history_blended_this_frame;
      g_sr_drawn_last_frame = device_data.has_drawn_sr;
      g_reactive_drawn_last_frame = game_device_data.reactive_opaque_scene_copied && UsesReactiveMask(device_data) && device_data.has_drawn_sr;
      g_smaa_ran_last_frame = game_device_data.smaa_last_frame == cb_luma_global_settings.FrameIndex;
      g_smaa_t2x_resolved_last_frame = game_device_data.t2x_frames.frame == cb_luma_global_settings.FrameIndex;
      g_wind_motion_draws_last_frame = game_device_data.wind_motion_draws.exchange(0);
      g_wind_motion_deferred_draws_last_frame = game_device_data.wind_motion_deferred_draws.exchange(0);
      // "MV Debug View" through Core's debug draw: the motion vectors (absolute, in pixels), the reactive mask or the T&C mask
      {
         ID3D11Texture2D* debug_texture = nullptr;
         switch (g_mv_debug_view)
         {
         case 1:
            debug_texture = game_device_data.motion_vectors.texture.get();
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::Abs;
            debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::RedOnly | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
            break;
         case 2:
         case 3:
            debug_texture = (g_mv_debug_view == 2 ? game_device_data.reactive_mask.texture.get() : game_device_data.tc_mask.texture.get());
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::RedOnly;
            debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
            break;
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
         else if (device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == game_device_data.motion_vectors.texture.get() || device_data.debug_draw_texture.get() == game_device_data.reactive_mask.texture.get() || device_data.debug_draw_texture.get() == game_device_data.tc_mask.texture.get()))
         {
            device_data.debug_draw_texture = nullptr;
         }
      }
#endif
      game_device_data.ssao_chain_ran_this_frame = false;
      game_device_data.gtao_tried_this_frame = false;
      game_device_data.gtao_history_blended_this_frame = false;
      if (game_device_data.gtao_last_frame != 0 && cb_luma_global_settings.FrameIndex - game_device_data.gtao_last_frame > IDLE_RELEASE_FRAMES)
      {
         game_device_data.gtao_last_frame = 0;
         game_device_data.gtao_scratch = {};
      }

      // Any frame SR didn't draw (off, failed, a menu without a scene) restarts its history at the next one
      game_device_data.sr_active = LatchSRFrame(device_data) && jitter_original && frame_params_original;
      game_device_data.sr_tried = false;
      game_device_data.motion_vectors_drawn = false;
      game_device_data.motion_blur_velocity_cb_copied = false;
      game_device_data.depth_srv = nullptr;
      game_device_data.reactive_opaque_scene_copied = false;
      // SMAA's scratch textures are released once idle, Core's intermediates included
      if (game_device_data.smaa_last_frame != 0 && cb_luma_global_settings.FrameIndex - game_device_data.smaa_last_frame > IDLE_RELEASE_FRAMES)
      {
         game_device_data.smaa_last_frame = 0;
         game_device_data.smaa_predication = {};
         ReleaseSMAAIntermediates(device_data);
      }
      // The jitter starts after a drawn frame (none while Luma TAA compiles, or while SR can't find its inputs)
      const SR::InstanceData* const sr_instance_data = (game_device_data.sr_active ? device_data.GetSRInstanceData() : nullptr);
      const bool sr_drew_last_frame = sr_instance_data && !device_data.force_reset_sr && sr_implementations[device_data.sr_type]->IsReady(sr_instance_data);
      // Our SMAA T2x in place of the game's: its own jitter (the game's fades out in motion and is half the reference offset)
      game_device_data.t2x_active = g_smaa_enable && g_smaa_t2x && !game_device_data.sr_active && jitter_original && frame_params_original;
      if (!game_device_data.t2x_active)
      {
         game_device_data.t2x_frames.Release();
      }
      // The next frame's wind motion starts cleared, at the motion vectors' size (the G-buffer's)
      if ((game_device_data.sr_active || game_device_data.t2x_active) && g_wind_motion && game_device_data.motion_vectors.rtv)
      {
         com_ptr<ID3D11DeviceContext> native_device_context;
         native_device->GetImmediateContext(&native_device_context);
         const std::unique_lock lock(game_device_data.wind_motion.mutex);
         if (EnsureTextureViews(native_device, GetViewTextureSize(game_device_data.motion_vectors.rtv.get()), DXGI_FORMAT_R32G32_UINT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data.wind_motion.views))
         {
            constexpr float zero[4] = {};
            native_device_context->ClearRenderTargetView(game_device_data.wind_motion.views.rtv.get(), zero);
         }
      }
      int32_t render_aa_option = RENDER_AA_GAME;
      int jitter_phases = VANILLA_JITTER;
      if (game_device_data.sr_active)
      {
         render_aa_option = AA_OPTION_OFF;
         jitter_phases = (sr_drew_last_frame ? GetSRJitterPhases(device_data, sr_instance_data) : STAMP_ONLY_JITTER);
      }
      else if (game_device_data.t2x_active)
      {
         render_aa_option = AA_OPTION_SMAA_T2X;
         jitter_phases = SMAA_T2X_JITTER;
      }
      else if (g_smaa_enable)
      {
         render_aa_option = AA_OPTION_SMAA;
         jitter_phases = NO_JITTER;
      }
      g_render_aa_option = render_aa_option;
      g_jitter_phases = jitter_phases;
      // SR resolves more texture detail: -1 mip bias at native resolution
      SetTextureMipLodBias(nullptr, device_data, (sr_drew_last_frame ? sr_implementations[device_data.sr_type]->GetMipLODBias(sr_instance_data) : 0.f));
   }

   void CleanExtraSRResources(DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.motion_vectors = {};
      game_device_data.motion_vectors_drawn = false;
      {
         const std::unique_lock lock(game_device_data.wind_motion.mutex);
         game_device_data.wind_motion.views = {};
      }
      game_device_data.exposure_downsample = nullptr;
      game_device_data.reactive_opaque_scene = {};
      game_device_data.reactive_mask = {};
      game_device_data.tc_mask = {};
      for (TextureViews& difference : game_device_data.reactive_difference)
      {
         difference = {};
      }
      game_device_data.rcas_output = {};
      game_device_data.bloom_split_scene = {};
      game_device_data.sr_exposure = {};
   }

   void LoadConfigs() override
   {
      auto& settings = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Dithering", settings.Dithering);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", settings.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", settings.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "LensFlareIntensity", settings.LensFlareIntensity);
      reshade::get_config_value(nullptr, NAME, "VignetteIntensity", settings.VignetteIntensity);
      reshade::get_config_value(nullptr, NAME, "FilmGrainIntensity", settings.FilmGrainIntensity);
      reshade::get_config_value(nullptr, NAME, "Exposure", settings.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", settings.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", settings.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", settings.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", settings.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", settings.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "XeGTAOEnable", g_gtao_enable);
      reshade::get_config_value(nullptr, NAME, "GTVBAOEnable", g_gtvbao_enable);
      reshade::get_config_value(nullptr, NAME, "FixCorruptedSaveWarning", g_fix_corrupted_save_warning);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& settings = cb_luma_global_settings.GameSettings;

      // Super Resolution itself is Core's combo, above
      ImGui::SeparatorText("Anti-Aliasing");
      // Super Resolution replaces SMAA only where it can engage (the game hooks are in)
      const bool sr_engaged = device_data.sr_type != SR::Type::None && !device_data.sr_suppressed && jitter_original && frame_params_original;
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Replaces the game's SMAA with Luma's (sharper, more complete edges; works with the game's Anti-Aliasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).", sr_engaged);
      ImGui::BeginDisabled(!g_smaa_enable);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_engaged);
      ImGui::EndDisabled();
      // RCAS runs after our SMAA or Super Resolution only
      ImGui::BeginDisabled(!g_smaa_enable && !sr_engaged);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      ImGui::EndDisabled();

      // The 3D LUT, the bloom, its lens flare, the film grain and the vignette all live in the tonemap (only the permutations that have them)
      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &settings.Exposure, default_luma_global_game_settings.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &settings.Contrast, default_luma_global_game_settings.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &settings.Saturation, default_luma_global_game_settings.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &settings.HighlightsDesaturation, default_luma_global_game_settings.HighlightsDesaturation, 0.f, 1.f, "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");
      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &settings.ColorGradingIntensity, default_luma_global_game_settings.ColorGradingIntensity, 0.f, 1.f, "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      ImGui::SeparatorText("Bloom");
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &settings.BloomIntensity, default_luma_global_game_settings.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

      ImGui::SeparatorText("Ambient Occlusion");
      DrawSettingCheckbox("XeGTAO Enable", "XeGTAOEnable", &g_gtao_enable, true, "Replaces the game's SSAO with XeGTAO (cleaner, more accurate ambient occlusion; requires SSAO on in the game's Options > Video (Advanced)).");
      DrawSettingCheckbox("GT-VBAO Enable", "GTVBAOEnable", &g_gtvbao_enable, false, "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.", !g_gtao_enable, false);
#if DEVELOPMENT || TEST
      ImGui::BeginDisabled(!g_gtao_enable);
      ImGui::SliderFloat("GTAO Final Value Power", &g_gtao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Midtone darkness of the occlusion (2.2 = Intel default). Not saved.");
      }
      ImGui::SliderFloat("GT-VBAO Final Value Power", &g_gtvbao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("GT-VBAO's darkness dial, in place of the one above while GT-VBAO Enable is on. Not saved.");
      }
      ImGui::SliderFloat("GTAO Radius Override", &g_gtao_radius_override, 0.f, 5.f, "%.3f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Radius in metres at 8 m view depth, scaled with depth (0 = the shader's EFFECT_RADIUS). Not saved.");
      }
      ImGui::SliderFloat("GTAO History Weight", &g_gtao_history_weight, 0.f, 0.98f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("The last frame's AO share while DLSS/FSR/XeSS/Luma TAA accumulate (0 = no AO history). Not saved.");
      }
#if DEVELOPMENT // The shader's debug blocks exist in DEVELOPMENT only
      ImGui::Combo("GTAO Debug View", &g_gtao_debug_view, "Off\0Depth gradient\0Normals\0AO x8\0Edges\0");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Written to the game's SSAO texture, so it shows through the ambient light. Not saved.");
      }
#endif
      ImGui::EndDisabled();
#endif

      ImGui::SeparatorText("Effects");
      DrawSettingSlider("Vignette Intensity", "VignetteIntensity", &settings.VignetteIntensity, default_luma_global_game_settings.VignetteIntensity, 0.f, 1.f, "Scales the game's vignette darkening (1 = vanilla, 0 = none).");
      DrawSettingSlider("Film Grain Intensity", "FilmGrainIntensity", &settings.FilmGrainIntensity, default_luma_global_game_settings.FilmGrainIntensity, 0.f, 2.f, "Scales the game's film grain (1 = vanilla, 0 = off).");
      DrawSettingSlider("Lens Flare Intensity", "LensFlareIntensity", &settings.LensFlareIntensity, default_luma_global_game_settings.LensFlareIntensity, 0.f, 2.f, "Lens-flare / glare strength (1 = vanilla, 0 = off).");
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &settings.VideoAutoHDREnable, default_luma_global_game_settings.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");
      ImGui::BeginDisabled(settings.VideoAutoHDREnable <= 0.5f);
      DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &settings.VideoAutoHDRBoost, default_luma_global_game_settings.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      ImGui::EndDisabled();
      DrawSettingCheckbox("Dithering", "Dithering", &settings.Dithering, default_luma_global_game_settings.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      ImGui::Checkbox("Hide Gameplay UI", &g_hide_ui);
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }

      ImGui::SeparatorText("Fixes");
      DrawSettingCheckbox("Fix Corrupted Save Warning", "FixCorruptedSaveWarning", &g_fix_corrupted_save_warning, true, "Stops the \"corrupted save\" warning at every start (caused by Steam Cloud's sync file in the save folder).");

#if DEVELOPMENT
      ImGui::SeparatorText("Motion Vectors (DLSS/FSR/XeSS/Luma TAA)");
      ImGui::Combo("MV Mode", &g_mv_mode, "Game\0Camera Only\0Objects Only\0Zero\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("The motion vectors SR (and SMAA T2x) get. Game: the camera velocity pass's, with the object velocity pass's on top.\n"
                           "Camera Only: no object motion. Objects Only: none on the static world. Zero: none. Not saved.");
      }
      ImGui::Checkbox("Wind Motion", &g_wind_motion);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Adds the wind's sway of foliage and other static instances, which the game's velocity passes miss. Not saved.");
      }
      ImGui::Combo("MV Debug View", &g_mv_debug_view, "Off\0Motion Vectors\0Reactive Mask\0T&C Mask\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Shows the motion vectors (absolute, in pixels), the reactive mask or the T&C mask through Core's debug draw. Not saved.");
      }
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Sunset Overdrive\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, improves SMAA anti-aliasing (with T2x) and replaces the game's SSAO with XeGTAO or GT-VBAO, plus 16x anisotropic filtering and a fix for the game's false corrupted save warning.\n"
         "Enable SSAO in the game's video settings for XeGTAO.\n"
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
                  "\nXeGTAO (Intel)"
                  "\nGT-VBAO (Mirko Salm)"
                  "\nAMD FidelityFX (RCAS + FSR)"
                  "\nNVIDIA NGX (DLSS)"
                  "\nIntel XeSS");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      Globals::SetGlobals(PROJECT_NAME, "Sunset Overdrive Luma mod", "", 1);

      // The scene and bloom are already float (R11G11B10). The tonemap writes R10G10B10A2 at the game's render resolution,
      // which SMAA, the T2x history and "PS_CopyBuffer" carry to the RGBA8 swapchain (the window size, pillarboxed to 16:9).
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      texture_upgrade_formats = {
         reshade::api::format::r10g10b10a2_unorm,
         reshade::api::format::r10g10b10a2_typeless,
      };
      // The render resolution is an option independent of the window, so we also match its 16:9 aspect ratio, not only the swapchain size
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::CustomAspectRatio;

      // Exclusive fullscreen is blocked (Core default); turn the game's fullscreen requests into a borderless window instead
      force_borderless = true;

      // The SR mip bias (the engine's samplers have none and no option for it)
      enable_samplers_upgrade = true;

      // The 16 tonemap permutations share "ToneMap_0x########.ps_5_0.hlsl"
      for (const uint32_t hash : shader_hashes_ToneMap.pixel_shaders)
      {
         redirected_shader_hashes["ToneMap"].insert(Shader::Hash_NumToStr(hash));
      }

#if DEVELOPMENT
      // Offline map of the exe-embedded engine shaders, for traces and the DevKit
      for (const auto& [hash, name] : std::initializer_list<std::pair<uint32_t, const char*>>{
              {0x92D51420, "ToneMap"},
              {0x7880CCF1, "ToneMap (Bloom)"},
              {0x86EE37B6, "ToneMap (LUT)"},
              {0xC291251A, "ToneMap (Bloom LUT)"},
              {0xE4EAD75E, "ToneMap (Grain)"},
              {0x6619803F, "ToneMap (Bloom Grain)"},
              {0x2A6A872A, "ToneMap (LUT Grain)"},
              {0xEE7FB6CC, "ToneMap (Bloom LUT Grain)"},
              {0x58E6385C, "ToneMap (Vignette)"},
              {0x633A5894, "ToneMap (Bloom Vignette)"},
              {0xD6B7231C, "ToneMap (LUT Vignette)"},
              {0xE3E7DD84, "ToneMap (Bloom LUT Vignette)"},
              {0x980ACE18, "ToneMap (Grain Vignette)"},
              {0x2F20FD47, "ToneMap (Bloom Grain Vignette)"},
              {0x902D30F9, "ToneMap (LUT Grain Vignette)"},
              {0xB2BBC089, "ToneMap (Bloom LUT Grain Vignette)"},
              {0xF7085ACD, "Copy Buffer (post tonemap)"},
              {0x2EB348CF, "Bright Pass"},
              {0x8EACA7B7, "Bright Pass Opaque"},
              {0x6EB0D51C, "Bright Pass Alpha"},
              {0xE2230CBF, "Bloom Blur Down"},
              {0x52300544, "Bloom Blur Up"},
              {0x0DEE3EB1, "Average Lum Accumulate"},
              {0x33A2F37D, "Average Lum Finalize"},
              {0x8948AF03, "SMAA Find Edges"},
              {0x0CC29EC5, "SMAA Compute Weights"},
              {0xD8DB5270, "SMAA Neighborhood Blend"},
              {0xFF745C34, "SMAA T2x Resolve Reproject"},
              {0x524BC7C4, "Linear Depth + Camera Velocity"},
              {0x928DFB65, "Object Velocity"},
              {0xD665B34D, "Motion Blur Pack Velocity"},
              {0xFCE207A5, "Motion Blur Apply"},
              {0x665173C0, "Motion Blur Downsample Color"},
              {0x6CDD786E, "Tex (copy)"},
              {0xA5ADD0FE, "Apply Light Linked List (deferred lighting)"},
              {0x172FF9A3, "SSAO Depth Downsample"},
              {0x7770B550, "SSAO Generate"},
              {0xA1CCFEC8, "SSAO Generate Interleaved"},
              {0xF70ADA39, "SSAO Blur Combine"},
              {0x4750F817, "SSAO Upsample"},
              {0x6854DB47, "SSAO Upsample Combine"},
              {0xFEB8BC17, "DoF Downsample Far"},
              {0x575FE7DF, "DoF Downsample Near"},
              {0x1C679396, "DoF Downsample Neighborhood Near"},
              {0x2D574464, "DoF Gather Neighborhood Near"},
              {0xBA698E9E, "DoF Generate Far"},
              {0x81F5F129, "DoF Generate Near"},
              {0x80649033, "Video YCbCr"},
              {0x0FA626B3, "Video NV12"},
              {0x11DDCB3A, "Video YCbCrA"},
              {0x26F1A4C4, "Quantize Color Buffer"},
           })
      {
         forced_shader_names.emplace(hash, name);
      }
#endif

      game = new SunsetOverdrive();
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   return TRUE;
}
