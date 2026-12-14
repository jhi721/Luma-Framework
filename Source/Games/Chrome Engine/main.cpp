#define GAME_CHROME_ENGINE 1

#define DISABLE_AUTO_DEBUGGER 1
// Without WM_ACTIVATE(WA_INACTIVE)/WM_KILLFOCUS on alt-tab the game never reacquires its input on return (keyboard, mouse and gamepad
// stay dead)
#define DISABLE_FOCUS_LOSS_SUPPRESSION 1
// "OnDrawOrDispatch" issues some game draws itself ("original_draw_dispatch_func"): the tonemap on the upscaled scene, the poster
// decals without their motion vector target, the fans, the reactive draws and the camera motion draws
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
#define ENABLE_LUMA_TAA 1
// The rigid view model draws read their first instance ("last_draw_dispatch_data") to find their engine instance record
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// Luma SMAA (1x or T2x) and RCAS on the tonemap's output ("RunPostTonemapAA"), in place of the game's SMAA T2x
#define ENABLE_SMAA 1
#define ENABLE_RCAS 1
// SMAA's area texture without its U-shape smoothing ("SMAA_AreaTex_SharpU.h"), paired with the morphological edge suppression of
// "Luma_SMAA_impl.hlsl"
#define SMAA_SMOOTH_U_SHAPES 0
// The motion vector blocks spliced into the stock shaders at creation ("PatchShaderBytecodeSync", MotionSpliceTable.h)
#define LUMA_PATCH_BYTECODE_SYNC 1

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\patched_draws.h"
#include "..\..\Core\includes\motion_vector_patch.h" // The reactive masks: "PatchPixelShaderReactive"
#include <safetyhook.hpp>

#include <chrono>
#include <fstream>
#include <intrin.h>
#include <numbers>
#include <shared_mutex>
#include <ShlObj.h>
#include <windowsx.h>

#include "MotionSpliceTypes.h"
#include "DeadIsland/ViewModelHashes.h"
#include "DeadIsland/ViewModelRigidHashes.h"
#include "DeadIsland/CameraMotionHashes.h"
#include "DeadIsland/RigidWorldHashes.h"
#include "DeadIsland/MotionSpliceTable.h"
#include "DyingLight/ViewModelHashes.h"
#include "DyingLight/ViewModelRigidHashes.h"
#include "DyingLight/CameraMotionHashes.h"
#include "DyingLight/RigidWorldHashes.h"
#include "DyingLight/MotionSpliceTable.h"

// One addon for the Chrome Engine 6 games: Dead Island Definitive Edition (DeadIslandGame.exe), Dead Island Riptide Definitive Edition
// (DeadIslandRiptideGame.exe, the same engine build) and Dying Light (DyingLightGame.exe). Their renderer is in engine_x64_rwdi.dll and
// rd3d11_x64_rwdi.dll (the exes are SteamStub launchers). What differs between the two engine builds is data ("EngineBuild"), picked by
// signature at device creation; shader hashes are shared (same hash, same bytecode), so their lists are the union of the games'. The
// executable only names the game.

namespace
{
   const char* g_game_name = "Dead Island Definitive Edition"; // From the executable name
   const wchar_t* g_settings_folder = L"DeadIslandDE";         // The game's folder in Documents (out\settings\video.scr)
   // Dying Light's own shaders (sky_clouds.mat, SkyClouds_0x975AA892) carry its sky settings
   bool g_dying_light = false;

   constexpr uint32_t SHADER_HASH_TONEMAP = 0xA6EC1DEC;
   // copy.mat AND copy_srgb.mat: the exclusive fullscreen final copy, the SMAA T2x history copy and many other copies share it
   constexpr uint32_t SHADER_HASH_COPY = 0x096C74CA;
   constexpr uint32_t SHADER_HASH_COPY_GAMMA_WINDOWED = 0x558540C8;
   // The Bink decode, then backyuv_bw.mat (Dying Light): the same decode, then the average of the R'G'B' channels (chosen by game state,
   // not by container)
   constexpr std::array<uint32_t, 2> SHADER_HASHES_BINK = {0x64AB7A2D, 0xAEDA956C};
   // smaa_edge_detection: reads 1_RGBA8_SRGB_B, writes binary edges into its own R8G8B8A8_TYPELESS target of the scene's size
   constexpr uint32_t SHADER_HASH_SMAA_EDGE_DETECTION = 0xA0523063;
   // smaa_blend_weight: writes its weights into 1_RGBA8_DIF, a G-buffer target of the scene's size and format
   constexpr uint32_t SHADER_HASH_SMAA_BLEND_WEIGHT = 0x6EC9BA8B;
   constexpr uint32_t SHADER_HASH_SMAA_NEIGHBORHOOD_BLEND = 0xD88184B1;
   // smaa_resolve (T2x): replaced to keep the 8-bit clamp of its velocity weight alpha on the upgraded targets
   constexpr uint32_t SHADER_HASH_SMAA_RESOLVE = 0xA67ABF78;
   const ShaderHashesList shader_hashes_game_smaa = {.pixel_shaders = {SHADER_HASH_SMAA_EDGE_DETECTION, SHADER_HASH_SMAA_BLEND_WEIGHT, SHADER_HASH_SMAA_NEIGHBORHOOD_BLEND, SHADER_HASH_SMAA_RESOLVE}};
   // The stock camera motion pass (drawn with SMAA T2x on): adds into 1_RG16F_MV (RTV0, R16G16_FLOAT, swapchain size) from the scene depth
   // (SRV0, R32G8X24_TYPELESS), minus the jitter it reads from the engine's table. UV, current minus previous, y down, unjittered.
   // Replaced to project relative to the camera, with the previous camera position in b11 (Includes/CameraRelative.hlsl).
   constexpr uint32_t SHADER_HASH_CAMERA_MOTION_VECTORS = 0x923B088C;
   // Poster decals (VS 0xB2C4B9E8): bind 1_RG16F_MV as RT3 and write zero motion under them after the camera pass (vanilla bug)
   constexpr uint32_t SHADER_HASH_POSTER_DECAL = 0xFD8C3EEA;
   // postprocess_*.mat, the 63 permutations of the post-tonemap grade ("PostProcess_0x########.ps_5_0.hlsl")
   constexpr std::array<uint32_t, 63> SHADER_HASHES_POST_PROCESS = {
      0x558F8E60, 0x0E20499B, 0x20E5F06A, 0x8036D48E, 0x11A7ACC3, 0x447BE6E7, 0xD8780C7E, 0x9877146E, 0xD84E647F, 0xAEBD6037, 0x98D07BD4,
      0x2DA06C62, 0xE3F2012A, 0xB97D882D, 0x7FEDBB0F, 0xC4B23BE8, 0x7A3E3CBF, 0xBED7F5DD, 0x20E0B2F4, 0xA7F82969, 0x9BFD2216, 0xC01379B4,
      0xB129A1BD, 0x4A4E8044, 0xEF643EB6, 0x3A658D75, 0x0C71538E, 0xF6297ACF, 0x9B298F94, 0x8339534D, 0x0B0A646F, 0xCA33140A, 0x80D36EC5,
      0xD42BAD58, 0x14C54FA9, 0xFA0CFB8B, 0xA9A670AF, 0x68FD4F1B, 0x39A3F00B, 0x7D567797, 0xFABD280A, 0xC20255E1, 0xA5F8BB77, 0xA244B0CA,
      0x1C26D023, 0xAB0FB14A, 0x9936601C, 0x63DC8106, 0x95842366, 0xBA423838, 0xCFA02BA5, 0x8B400DBC, 0xE7DEA83B, 0x410B9DED, 0x781D7B13,
      0xEED943B4, 0x82DFF72B, 0x45D95DCB, 0x7E5BB412, 0xAD611F2E, 0x1E2BEF4F, 0xF1EA05F4, 0x81941838};
   const ShaderHashesList shader_hashes_post_process = {.pixel_shaders = {SHADER_HASHES_POST_PROCESS.begin(), SHADER_HASHES_POST_PROCESS.end()}};
   // The motion vector lists below come from the engine build's generated tables ("EngineBuild"), set by "SelectEngineBuild" at device
   // creation (empty for an unknown build). First-person view model ("_hl" / hero_*) skinned VS, their motion block spliced in at
   // creation, and the camera-cancel PS they pair with (ViewModelHashes.h)
   ShaderHashesList<> shader_hashes_viewmodel_vs;
   ShaderHashesList<> shader_hashes_viewmodel_camera_cancel_ps;
   // First-person rigid instanced items (weapons, knife...) spliced the same way, with the previous world of their instance record from
   // "RigidViewModelHook" in b11 (ViewModelRigidHashes.h)
   ShaderHashesList<> shader_hashes_viewmodel_rigid_vs;
   // Rigid instanced world items (doors, props, vehicles) spliced (and the instanced wind VS, replaced) to write their object motion from the previous
   // world of their instance record ("RigidViewModelHook"), read at "INSTANCE_WORLDS_SLOT" (RigidWorldHashes.h, Includes/InstancePrevious.hlsl)
   ShaderHashesList<> shader_hashes_rigid_world_vs;
   constexpr uint32_t INSTANCE_WORLDS_SLOT = 32;
   // Spinning ceiling fans (int_fan_a_on, int_fan_b_on): their blades turn by a rotation in the material's cb0 rows 1..3, of which the
   // engine keeps no previous one. Replaced (FanVS_0x10C36AF9) to read the last frame's copy of those rows at VS b10 (Luma's copy of cb0,
   // per fan, see "fan_rotations") and the instance worlds like the rigid world items.
   constexpr uint32_t SHADER_HASH_FAN_VS = 0x10C36AF9;
   constexpr uint32_t FAN_PREVIOUS_ROTATION_CBUFFER_SLOT = 10;
   // "ViewModelConstants" ("LumaViewModel" in Includes/CameraRelative.hlsl), for the view model VS, the camera pass replacement and
   // the camera motion PS
   constexpr uint32_t VIEW_MODEL_CBUFFER_SLOT = 11;
   // The pickup highlight (PS 0xA89B80B3) redraws the item under the crosshair with depth "EQUAL". Replaced (HighlightVS_0x9B23E7BE) to
   // project like the spliced view model rigid VS when VS b10 is bound: for the meshes those drew this frame (see "relative_projection_meshes"),
   // with a copy of the per-view b2 they drew with. The stock projection, from its own b2, misses their depth.
   constexpr uint32_t SHADER_HASH_HIGHLIGHT_VS = 0x9B23E7BE;
   constexpr uint32_t HIGHLIGHT_VIEW_CBUFFER_SLOT = 10;

   // The draws after the camera pass without motion vectors of their own: they keep the camera motion and depth of what lies behind
   // them (none writes depth), so they write FSR's, XeSS's and Luma TAA's masks ("DrawWithReactiveMask"). Water, RT0 only, depth test
   // only: Dead Island's (ocean_a, lake_a, sewer_a, cave_a, horizon_pools_water) and Dying Light's (ocean_a, sewer_*, cave_a_top, blood_a:
   // the ocean_a template's 4th pass). Glass: one family (cube map reflection with a fresnel term, o0 only, RT0 SRC_ALPHA /
   // INV_SRC_ALPHA in every .mp pass), Dead Island's (glass_*_trn, lamp_lux_glass; ve_sedan_c_glass; ve_bus_a_windows*) and Dying
   // Light's (glass_b_trn, the direct twin; wl_camper_outside_glass; fridge/lab door glass; glass_simple and interior windows;
   // ve_sedan_c_glass), from the asm and .mp blend census of both caches. The particles PS both games share. All are single target
   // and patchable in every reactive mode (verified offline on WARP).
   constexpr std::array<uint32_t, 2> SHADER_HASHES_WATER = {0x3B5D324E, 0x36E3A838};
   // Water, then glass (Dead Island's, then Dying Light's) and particles
   constexpr std::array<uint32_t, 11> SHADER_HASHES_REACTIVE = {
      SHADER_HASHES_WATER[0], SHADER_HASHES_WATER[1], 0xB42E3F44, 0x6816B717, 0xA8DD2516, 0x64C2CC5B, 0x8B249BFB, 0x5782E59D, 0x1D9FB97E, 0xCA0466B8, 0xF6780255};
   const ShaderHashesList shader_hashes_reactive = {.pixel_shaders = {SHADER_HASHES_REACTIVE.begin(), SHADER_HASHES_REACTIVE.end()}};
   // These saturated a scalar specular (their last "mul_sat", BRDF * N.L before the light color) into R11G11B10_FLOAT, which clipped
   // glints to 1 (RenoDX's DL mod unclamps it too). Dead Island: its water (the above, and its unspliced twins: blood_b 0x7280BD07,
   // water_jungle/water_dirty* 0x97EF5999, water_jungle_noref 0x615CF69C, water_box_river_wasteland_a 0xF50CAA90). Dying Light: its
   // water (the above; its twin for blood_b and museum_b; blood_b_bath; fountain_water; water_box_river_wasteland_a) and zombie_vision's
   // camera light. Patched in the bytecode, together with the splice where there is one, as a file replacement would drop the splice
   // and the reactive patches made from it: clamp(x, 0, SCENE_SPECULAR_MAX) instead, like the deferred lights' replacements. Mirrors
   // Includes/Settings.hlsl "SCENE_SPECULAR_MAX" (its HDR value). Gated at creation on TONEMAP_TYPE >= 1 as compiled (SDR keeps the
   // clamp): switching TONEMAP_TYPE needs a game restart for the water.
   constexpr std::array<uint32_t, 11> SHADER_HASHES_SCALAR_SPECULAR = {
      SHADER_HASHES_WATER[0], 0x7280BD07, 0x97EF5999, 0x615CF69C, 0xF50CAA90, SHADER_HASHES_WATER[1], 0xC24E43EF, 0x01D5530F, 0x6ECFF17B, 0xA1283EEB, 0xBE278F5F};
   constexpr float SCENE_SPECULAR_MAX = 10.f;
   // Water and particles spliced to write their camera motion at their own depth (CameraMotionHashes.h, SV_Target6) into 1_RG16F_MV,
   // bound at "MOTION_VECTOR_SLOT" after the camera pass for the draws whose RT0 blending is off (overwritten) or SRC_ALPHA /
   // INV_SRC_ALPHA (blended the same way by the PS's weight, "PatchedDraws::OnCreateBlendState"). They read copies of the camera
   // pass's b2 and b0 at b9 and b10, which no game shader binds (census of both caches).
   ShaderHashesList<> shader_hashes_camera_motion_ps;
   constexpr uint32_t CAMERA_VIEW_COPY_CBUFFER_SLOT = 9;
   constexpr uint32_t CAMERA_MOTION_COPY_CBUFFER_SLOT = 10;
   // Past the G-buffer's 4 targets. The masks' slot is the last one: the reactive patch takes the camera motion PS (game targets below it).
   // Every game blend state max blends it. Luma_CE_SRInputs.hlsl's "reactive_constant_ps" writes SV_Target7.
   constexpr uint32_t MOTION_VECTOR_SLOT = 6;
   constexpr uint32_t REACTIVE_SLOT = 7;
   // The reactive patches only read "target_slot" (the game's targets must be below it) and the input registers (below the position's)
   constexpr MotionVectorPatch::Layout REACTIVE_LAYOUT = {.object_slot = 0, .current_position_register = 32, .previous_position_register = 32, .target_slot = REACTIVE_SLOT};
   // avg.mat: the exposure average, reads the previous exposure (LUM_16x16_PRV) at t1
   constexpr uint32_t SHADER_HASH_EXPOSURE_AVERAGE = 0x28180B36;
   // The first pass of each of the scene's post effects after the transparents (render_loop.ppfx): prv_lrp and prv_add (the previous
   // frame's blend), dof_far_mask (and dof_far_mask_nvidia), dof_near_mask, blur_all (the blur mask of radial blur, aberration, shake
   // and screen drops). The upscaler draws at the first one and writes back into the scene, so these, the exposure and the glow read
   // it antialiased (DLSS POST); without any of them, at the tonemap. Under the render scale, it goes into an output size twin of the
   // scene, which the passes up to the tonemap read and write in its place ("DrawWithSceneTwins").
   // prv_lrp and prv_add (one PS): read the previous frame's scene copy (1_RG11B10F_PRV, DL's half size _2_PRV)
   constexpr uint32_t SHADER_HASH_PREVIOUS_BLEND = 0x4FFD9749;
   // DL's NVdofBokeh (main.ppfx, "i_nvidia_dof_on"): its first pass. The chain loads texels by pixel position from render size targets, so
   // it can't read output size twins: under the render scale, with it drawn last frame, the upscaler waits for the next hook past it.
   constexpr uint32_t SHADER_HASH_NVDOF_FIRST = 0x7AD9C0BE;
   // DL's NVIDIA ShadowLib (GFSDK_ShadowLib_DX11.win64.dll): every PS of its screen space pass (the shadow quality settings pick one,
   // e.g. PCSS 0x894A216F) loads the depth at SV_Position but rebuilds the position from the full screen quad's unjittered NDC (TEXCOORD0
   // xy / w): under a jitter the two disagree by it, and the shadow edges shimmer. Their viewport is shifted by the jitter, which moves
   // only the interpolated NDC. Its other passes (the combine 0xCDE1B98E reads by TEXCOORD1 UV) stay as drawn.
   const ShaderHashesList shader_hashes_nvidia_shadow = {.pixel_shaders = {0x016042A8, 0x06809E82, 0x08A457D4, 0x0D605F82, 0x0F9BCF0F, 0x1718ED45, 0x17856990, 0x251E28B5, 0x35765A8C, 0x3CE60AC0, 0x4FD6BE04, 0x52901D82,
                                                            0x56BD9B74, 0x61EB9B2E, 0x6C614D8E, 0x7BC5878C, 0x82587909, 0x894A216F, 0x9511A034, 0x9EBA4DDC, 0xA9A37A73, 0xAA08BF30, 0xAE40454C, 0xBB85C9A9,
                                                            0xBF3B8B8C, 0xC05521D7, 0xC4593070, 0xCEE9F7A9, 0xDDEDA359, 0xE0EDE265, 0xE11FE300, 0xE292373B, 0xE8617937, 0xEB3AA266}};
   constexpr std::array<uint32_t, 4> SHADER_HASHES_SCENE_POST_FIRST = {SHADER_HASH_PREVIOUS_BLEND, 0xFBEB2B2A, 0xF7AA02AB, 0x5B8DD442};
   const ShaderHashesList shader_hashes_scene_post_first = {.pixel_shaders = {SHADER_HASHES_SCENE_POST_FIRST.begin(), SHADER_HASHES_SCENE_POST_FIRST.end()}};
   // Luma_CE_SRInputs.hlsl
   constexpr uint32_t SHADER_HASH_SR_EXPOSURE = CompileTimeStringHash("CE SR Exposure CS");
   constexpr uint32_t SHADER_HASH_REACTIVE_MASKS = CompileTimeStringHash("CE Reactive Masks CS");
   constexpr uint32_t SHADER_HASH_REACTIVE_CONSTANT = CompileTimeStringHash("CE Reactive Constant PS");
   constexpr uint32_t SHADER_HASH_SCENE_WRITE_BACK = CompileTimeStringHash("CE Scene Write Back PS");
   // Luma_CE_Curves.hlsl
   constexpr uint32_t SHADER_HASH_CURVES_DEQUANTIZE = CompileTimeStringHash("CE Curves Dequantize CS");
   // Luma_CE_SMAA.hlsl, and SMAA T2x's own passes ("SMAA_T2X" in Luma_SMAA_impl.hlsl; the edge detection and the VS are 1x's)
   constexpr uint32_t SHADER_HASH_SMAA_PREDICATION = CompileTimeStringHash("CE SMAA Predication CS");
   constexpr uint32_t SHADER_HASH_SMAA_GAMMA_SNAPSHOT = CompileTimeStringHash("CE SMAA Gamma Snapshot PS");
   constexpr uint32_t SHADER_HASH_SMAA_T2X_WEIGHT = CompileTimeStringHash("CE SMAA T2x Blending Weight Calculation PS");
   constexpr uint32_t SHADER_HASH_SMAA_T2X_BLEND = CompileTimeStringHash("CE SMAA T2x Neighborhood Blending PS");
   constexpr uint32_t SHADER_HASH_SMAA_T2X_RESOLVE = CompileTimeStringHash("CE SMAA T2x Resolve PS");
   // Our scratch textures (the reactive masks, the SMAA chain, XeGTAO's) are released after this many frames unused (MEM-11)
   constexpr uint32_t IDLE_RELEASE_FRAMES = 600;
   // The game's half resolution HBAO: the HBAO PS and its dilation mask PS (half res), then blur X + upsample CS, all before blur Y +
   // temporal CS, whose dispatch XeGTAO replaces ("RunXeGTAO"). They are skipped while XeGTAO replaced the last frame's blur Y.
   const ShaderHashesList shader_hashes_hbao_skipped = {.pixel_shaders = {0xCF80857B, 0xC0B8A551}, .compute_shaders = {0x94DB2A66}};
   constexpr uint32_t SHADER_HASH_HBAO_BLUR_Y = 0x2FAF27D1;
   // XeGTAO's passes ("Luma_CE_XeGTAO.hlsl"); the two denoisers differ only by "XE_GTAO_FINAL_APPLY". GT-VBAO's main pass replaces
   // XeGTAO's; under the AO history with 1 slice and Core's FAST noise.
   constexpr uint32_t SHADER_HASH_GTAO_PREFILTER = CompileTimeStringHash("CE XeGTAO Prefilter Depths CS");
   constexpr uint32_t SHADER_HASH_GTAO_MAIN = CompileTimeStringHash("CE XeGTAO Main Pass CS");
   constexpr uint32_t SHADER_HASH_GTAO_DENOISE_1 = CompileTimeStringHash("CE XeGTAO Denoise Pass 1 CS");
   constexpr uint32_t SHADER_HASH_GTAO_DENOISE_2 = CompileTimeStringHash("CE XeGTAO Denoise Pass 2 CS");
   constexpr uint32_t SHADER_HASH_GTVBAO_MAIN = CompileTimeStringHash("CE GT-VBAO Main Pass CS");
   constexpr uint32_t SHADER_HASH_GTVBAO_TEMPORAL_MAIN = CompileTimeStringHash("CE GT-VBAO Temporal Main Pass CS");
   constexpr uint32_t SHADER_HASH_GTAO_TEMPORAL = CompileTimeStringHash("CE XeGTAO Temporal CS");
   // XeGTAO's main pass at half resolution ("CE_GTAO_HALF_RES") and its bilateral upsample back to full resolution
   constexpr uint32_t SHADER_HASH_GTAO_MAIN_HALF = CompileTimeStringHash("CE XeGTAO Main Pass Half CS");
   constexpr uint32_t SHADER_HASH_GTAO_UPSAMPLE = CompileTimeStringHash("CE XeGTAO Upsample CS");
   constexpr UINT GTAO_TEMPORAL_CBUFFER_SLOT = 10; // "LumaGTAOTemporal" (XeGTAOTemporal.hlsl), CS only

   bool g_gtao_enable = true;
   bool g_gtvbao_enable = false;
   // Matched to each game's native AO in its AO buffer: Dead Island's Chrome HBAO here, Dying Light's NVIDIA HBAO+ in "DllMain"
   // (measured in a lit interior: total 1.15x/1.13x, p75-p99 ~1.0-1.2x, strongest 1-10% 0.68-0.75x)
   float g_gtao_final_value_power = 0.7f;
   float g_gtvbao_final_value_power = 0.3f;
   // Calibration knobs, development and test builds tune them (not persisted)
#if DEVELOPMENT || TEST
   float g_gtao_radius_override = 0.f; // > 0 overrides the shader's EFFECT_RADIUS (metres)
   float g_gtao_history_weight = 0.9f; // The AO history's share while SR accumulates, 0 = no history
   bool g_gtao_half_res = true;        // XeGTAO's main pass at half resolution (GT-VBAO's stays at full resolution)
#else
   constexpr float g_gtao_radius_override = 0.f;
   constexpr float g_gtao_history_weight = 0.9f;
   constexpr bool g_gtao_half_res = true;
#endif
#if DEVELOPMENT
   int g_gtao_debug_view = 0; // 0 off, 1 depth gradient, 2 normals, 3 AO x8, 4 edges
#else
   constexpr int g_gtao_debug_view = 0;
#endif

   bool g_smaa_enable = true;
   bool g_smaa_t2x = false;
   float g_rcas_sharpness = 0.f;
   bool g_hide_ui = false; // Session-only, never saved (UIV-HUI-3)
   // "RenderScale": the share of the user's resolution the engine renders at, from the next game start ("ResolutionPatch").
   // Development builds only until the passes after the upscaler and the UI draw at the output size.
   float g_render_scale = 1.f;
   constexpr float MIN_RENDER_SCALE = 0.5f;
#if DEVELOPMENT
   bool g_smaa_predication = true;
   int g_smaa_debug_view = 0; // 0 off, 1 edges, 2 predication
#else
   constexpr bool g_smaa_predication = true;
#endif

#if DEVELOPMENT
   // Development knobs, not saved: the reactive masks' tuning and the A/B toggles
   bool g_sr_reactive_enable = true;
   float g_sr_reactive_scale = 1.f;           // The draws' reactivity, scaled (AMD's default 1)
   float g_sr_reactive_threshold = 0.5f;      // Under it 0, over it 0.9 (the siblings' 0.5, FMSK-10); 0: the scaled reactivity, capped at 0.9
   float g_sr_opaque_water_reactivity = 0.3f; // The reactivity of water drawn with blending off, before the scale and threshold
   bool g_rigid_vm_prev_enable = true;        // Off: the rigid view model VS get no previous world (the motion of a world-static item), for A/B
   bool g_sr_before_post = true;              // Off: the upscaler draws at the tonemap, after the scene's post passes, for A/B
   bool g_morph_prev_enable = true;           // Off: the morph builds get no previous weights (no blend shape motion), for A/B
   bool g_rigid_world_prev_enable = true;     // Off: the rigid world items get no previous world (no motion of their own), for A/B
   bool g_nvidia_shadow_jitter_fix = true;    // Off: DL's NVIDIA shadows drawn unshifted ("shader_hashes_nvidia_shadow"), for A/B
   bool g_curves_dequantize = true;           // Off: the HDR post process reads CURVES as stored ("DequantizeCurves"), for A/B
   // "BoneHistoryPatch": the frames a skeleton may go without a commit and keep its previous pose (longer: none for a frame)
   int g_bone_history_max_gap = 8;
#else
   constexpr bool g_sr_reactive_enable = true;
   constexpr float g_sr_reactive_scale = 1.f;
   constexpr float g_sr_reactive_threshold = 0.5f;
   constexpr float g_sr_opaque_water_reactivity = 0.3f;
   constexpr bool g_rigid_vm_prev_enable = true;
   constexpr bool g_sr_before_post = true;
   constexpr bool g_morph_prev_enable = true;
   constexpr bool g_rigid_world_prev_enable = true;
   constexpr bool g_curves_dequantize = true;
   constexpr bool g_nvidia_shadow_jitter_fix = true;
   constexpr int g_bone_history_max_gap = 8;
#endif

   // Assumptions the offline analysis could not prove, counted per frame for the luma MCP ("luma_dev_values"). "frame" holds the frame being
   // drawn, "last" the previous finished one (what the MCP reads). Draws are counted on whichever thread issues them: approximate if the
   // engine ever draws these passes on several threads at once.
   struct FrameCounters
   {
      uint32_t tonemap_draws = 0;
      uint32_t post_process_draws = 0;
      uint32_t final_copies = 0;            // 0x096C74CA onto a back buffer (exclusive fullscreen path)
      uint32_t final_copies_windowed = 0;   // 0x558540C8 onto a back buffer
      uint32_t final_copy_fp16_sources = 0; // final copies whose source view is R16G16B16A16_FLOAT (the mirror chain reached 1_RGBA8_SRGB_A)
      uint32_t bink_draws = 0;
      uint32_t bink_back_buffer_draws = 0;
      uint32_t bink1_draws = 0;             // Bink draws decoded as limited range (the latest open video is Bink 1)
      uint32_t hidden_ui_draws = 0;         // back buffer draws skipped by "Hide Gameplay UI"
      uint32_t back_buffer_rect_scales = 0; // back buffer viewports and scissors scaled to the output size ("ResolutionPatch")
      uint32_t depth_pass_unbound = 0;      // draws into an output size mirror with the render size depth, which they don't test: drawn without it
      uint32_t depth_pass_draws = 0;        // additive draws into an output size mirror with the render size depth, drawn at that size
      uint32_t depth_pass_unsupported = 0;  // the others (depth or stencil tested, not additive): drawn as they are, clipped to the depth's size
      uint32_t sr_draws = 0;
      uint32_t sr_before_post_draws = 0;    // of those, before the scene's post passes (else at the tonemap)
      uint32_t scene_twin_draws = 0;        // draws from the upscaler to the tonemap given output size twins ("DrawWithSceneTwins")
      uint32_t scene_twin_refreshes = 0;    // twins blended onto before this frame wrote them: the engine's texture stretched in first
      uint32_t scene_twin_depth_tested = 0; // render size targets drawn with a depth or stencil test: kept at the render size
      uint32_t scene_twin_copies_back = 0;  // twins scaled back into the engine's textures after the tonemap
      uint32_t scene_twins = 0;             // twins alive at present
      uint32_t scene_twin_nvdof_waits = 0;  // upscaler hooks skipped under the render scale for DL's NVIDIA DOF ("SHADER_HASH_NVDOF_FIRST")
      uint32_t scene_mip_bias_switches = 0; // the upscaler's mip bias turned on or off between draws ("scene_mip_bias")
      uint32_t nvidia_shadow_shifts = 0;    // DL's NVIDIA shadow passes drawn shifted by the jitter ("shader_hashes_nvidia_shadow")
      uint32_t camera_pass_draws = 0;
      uint32_t camera_pass_previous_eyes = 0; // Camera passes given the previous camera position (else the stock world-space math)
      uint32_t smaa_skipped_draws = 0;
      // Luma SMAA after the tonemap; of those, with depth predication, and T2x resolves with a history
      uint32_t smaa_runs = 0;
      uint32_t smaa_predicated_runs = 0;
      uint32_t t2x_resolves = 0;
      uint32_t t2x_phase = 0; // The jitter phase + 1 of the last T2x resolve (0: none, its first frame or 1x)
      uint32_t poster_rt3_unbinds = 0;
      uint32_t viewmodel_replaced_draws = 0;
      uint32_t viewmodel_unreplaced_draws = 0; // camera-cancel PS with a VS outside the replaced set: no full motion there
      uint32_t camera_cb_misses = 0;           // upscaler draws with the fallback camera (no upload of the camera pass's b2 copied)
      uint32_t reactive_draws = 0;             // water, glass and particle draws that wrote the reactive masks
      uint32_t camera_motion_draws = 0;        // water and particle draws that wrote their camera motion
      // "RigidViewModelHook" calls and, in "rigid_vm_slots_written", the instance records it stored (engine job threads, see
      // "EngineThreadCounters")
      uint32_t rigid_vm_hook_calls = 0;
      // "BoneHistoryPatch" (engine job threads, see "EngineThreadCounters"): skeleton pose commits that kept the displayed pose as the previous one,
      // repeated commits within one update (their previous pose kept), commits after a gap (no previous pose this frame)
      uint32_t bone_history_commits = 0;
      uint32_t bone_history_repeat_commits = 0;
      uint32_t bone_history_gap_commits = 0;
      // Rigid world item draws; of those, the ones with a moving instance (their previous worlds bound), and those instances
      uint32_t rigid_world_draws = 0;
      uint32_t rigid_world_moving_draws = 0;
      uint32_t rigid_world_moving_instances = 0;
      // Fan draws; of those, with the last frame's rotation bound, and those keyed by their material alone (no live instance record)
      uint32_t fan_draws = 0;
      uint32_t fan_previous_draws = 0;
      uint32_t fan_unkeyed_draws = 0;
      // Pickup highlight draws; of those, projected relative to the camera
      uint32_t highlight_draws = 0;
      uint32_t highlight_relative_draws = 0;
      uint32_t rigid_vm_slots_written = 0;
      // Rigid view model draws; of those, the ones whose slot holds a fresh record (the CPU side of the VS's bitwise match, which isn't
      // observable here) and, of those, the ones whose previous world differs from the current one
      uint32_t rigid_vm_draws = 0;
      uint32_t rigid_vm_matched = 0;
      uint32_t rigid_vm_prev_differs = 0;
      // "MorphHook": morph constant builds, those given previous weights, those whose union of targets didn't fit (engine render threads,
      // see "EngineThreadCounters")
      uint32_t morph_hook_calls = 0;
      uint32_t morph_previous_builds = 0;
      uint32_t morph_union_overflows = 0;
      // XeGTAO runs at the blur Y dispatch; of those, with a blended AO history, with the main pass at half resolution and without the
      // G-buffer normals (derived from depth); the native HBAO passes skipped
      uint32_t gtao_runs = 0;
      uint32_t gtao_history_used = 0;
      uint32_t gtao_half_res_runs = 0;
      uint32_t gtao_normals_missing = 0;
      uint32_t gtao_native_skips = 0;
      uint32_t curves_dequantizations = 0; // "DequantizeCurves" runs
   };
   FrameCounters g_frame_counters;
   FrameCounters g_last_frame_counters;
   // The "FrameCounters" the engine's job and render threads increment, moved into "g_last_frame_counters" at present (the hooks run
   // concurrently with it, so a frame's count can lose or gain the increments that straddle the present)
   struct EngineThreadCounters
   {
      std::atomic<uint32_t> rigid_vm_hook_calls = 0;
      std::atomic<uint32_t> rigid_vm_slots_written = 0;
      std::atomic<uint32_t> bone_history_commits = 0;
      std::atomic<uint32_t> bone_history_repeat_commits = 0;
      std::atomic<uint32_t> bone_history_gap_commits = 0;
      std::atomic<uint32_t> morph_hook_calls = 0;
      std::atomic<uint32_t> morph_previous_builds = 0;
      std::atomic<uint32_t> morph_union_overflows = 0;
   };
   EngineThreadCounters g_engine_thread_counters;
   // Cumulative: frames with the tonemap but no postprocess draw (the UI and the final copy then read a target nothing upgraded may have
   // written), frames with the tonemap but no mapped final copy (the frame would reach the display without the display map)
   uint32_t g_frames_without_post_process = 0;
   uint32_t g_frames_without_final_copy = 0;
   // Upgraded mirrors alive at the last present: expected 3 (1_RGBA8_SRGB_A, _B, _PRV_A); more means the chain caught another target
   uint32_t g_mirrored_resources = 0;

   // An upscaler on for the frame being drawn, latched at present ("LatchSRFrame"): the selection can change mid frame
   bool g_sr_active = false;

#if DEVELOPMENT
   int g_mv_debug_view = MV_DEBUG_VIEW_OFF;
#endif

   struct ChromeEngineGameDeviceData final : GameDeviceData
   {
      // This frame's camera motion pass ("SHADER_HASH_CAMERA_MOTION_VECTORS") target and depth, dropped at present
      com_ptr<ID3D11Resource> motion_vectors;
      com_ptr<ID3D11Resource> depth;
      com_ptr<ID3D11ShaderResourceView> sr_output_srv;
      // This frame's jitter as applied (pixels, +y down): read from the scene's projection by the camera pass, else the one written into
      // the engine's jitter table at the last present
      std::array<float, 2> jitter = {};
      // The last back buffer viewport and scissor scaled to the output size ("ResolutionPatch"): one the engine binds differs
      D3D11_VIEWPORT back_buffer_viewport = {};
      // The render target 0 of the last draw, and whether it is a back buffer's ("ResolutionPatch"): looked up again only when it changes.
      // Held, so its address can't key another view; dropped at present.
      com_ptr<ID3D11RenderTargetView> last_rt0;
      bool last_rt0_is_back_buffer = false;
      D3D11_RECT back_buffer_scissor = {};
      // The upscaler's mip bias, set at present, reaches only the scene's draws: those with the render size depth bound, up to the
      // upscaler or the tonemap. The shadow maps (their own depth), the post chain and the UI keep the game's mips. The depth of the last
      // draw is held like "last_rt0" and dropped at present.
      float scene_mip_bias = 0.f;
      bool scene_mip_bias_applied = false;
      com_ptr<ID3D11DepthStencilView> last_dsv;
      bool last_dsv_is_scene = false;
      // From the tonemap to the final copy ("ResolutionPatch"): the draws into its output size mirrors that still test the render size
      // depth draw at that size into "depth_pass_target", added onto the mirror ("additive_blend")
      bool post_tonemap = false;
      TextureViews depth_pass_target;
      com_ptr<ID3D11BlendState> additive_blend;
      // The upscaler drew this frame: SMAA's passes after the tonemap are skipped
      bool upscaled = false;
      // For the upscaler before the scene's post passes: the last tonemap's scene (1_RG11B10F_A, its t0), the last exposure average's
      // previous exposure (LUM_16x16_PRV, its t1: the last frame's exposure until this frame's average, unlike the pooled LUM_16x16_A the
      // tonemap reads), a view of that scene to write the upscaler's output back
      com_ptr<ID3D11ShaderResourceView> scene_srv;
      com_ptr<ID3D11ShaderResourceView> previous_exposure_srv;
      com_ptr<ID3D11RenderTargetView> scene_rtv;
      // Under the render scale, from the upscaler before the scene's post passes to the tonemap ("scene_twins_active"): the output size
      // twins of the render size targets those passes draw into, bound in their place ("DrawWithSceneTwins"), keyed by the engine's
      // texture and views, whose references they hold (else a released texture's address could key a new one). A twin is read in place
      // of its texture only once written this frame ("written_frame"), or by the previous frame's blend (its history). Released when the
      // sizes change, the render scale goes or they go unused for "IDLE_RELEASE_FRAMES".
      struct SceneTwin
      {
         com_ptr<ID3D11Texture2D> original;
         com_ptr<ID3D11Texture2D> twin;
         com_ptr<ID3D11ShaderResourceView> twin_srv; // In its first render target view's format, for the copy back
         uint32_t written_frame = UINT32_MAX;
         uint32_t copied_back_frame = UINT32_MAX;
      };
      struct SceneTwinView
      {
         com_ptr<ID3D11View> original;
         com_ptr<ID3D11View> twin;
      };
      std::unordered_map<ID3D11Resource*, SceneTwin> scene_twins;
      std::unordered_map<ID3D11View*, SceneTwinView> scene_twin_views;
      uint2 scene_twins_render_size = {};
      uint2 scene_twins_output_size = {};
      bool scene_twins_active = false;
      uint32_t scene_twins_frame = 0;
      uint32_t nvdof_frame = UINT32_MAX;   // The last frame "SHADER_HASH_NVDOF_FIRST" drew
      com_ptr<ID3D11Texture2D> scene_twin; // The scene's, for the MCP

      void ReleaseSceneTwins()
      {
         scene_twins.clear();
         scene_twin_views.clear();
         scene_twin.reset();
         scene_rtv.reset();
         scene_twins_active = false;
      }
      // CPU copies of the camera pass's per-view b2 uploads (pooled, Map(WRITE_DISCARD) several times a frame). Every call but
      // "MayBeRegistered" under "camera_constants_mutex": a destroyed buffer's release can come from another thread.
      std::shared_mutex camera_constants_mutex;
      PatchedDraws::ObjectConstants camera_constants;
      // This frame's camera from the camera pass's projection, dropped at present (0 FOV: none, the upscaler takes a fallback)
      float camera_vert_fov = 0.f;
      float camera_near = 0.f;
      float camera_far = 0.f;
      // The camera last logged
      float logged_vert_fov = 0.f;
      float logged_near = 0.f;

      // The upscalers' exposure: the tonemap's multiplier, written right before the upscaler ("WriteSRExposure")
      TextureViews sr_exposure;
      // FSR's, XeSS's and Luma TAA's masks: what the draws without motion vectors wrote (x reactivity, y transparency & composition,
      // max blended, at the motion vectors' size), created and cleared at the camera pass; the two R8 masks the fill makes of it at the
      // upscaler. "masks_ready": cleared this frame. "masks_frame": the frame of the last fill, for "IDLE_RELEASE_FRAMES".
      TextureViews draws_mask;
      TextureViews reactive_mask;
      TextureViews transparency_mask;
      bool masks_ready = false;
      uint32_t masks_frame = 0;
      // The mask draws' pixel shaders with the mask output, by "MotionVectorPatch::ReactiveMode" and hash (null: unpatchable), patched
      // on first use
      std::shared_mutex reactive_shaders_mutex;
      std::unordered_map<uint32_t, com_ptr<ID3D11PixelShader>> reactive_pixel_shaders[size_t(MotionVectorPatch::ReactiveMode::ADDITIVE_ONE) + 1];
      // Seconds between the last two presents, -1 before the second one (FSR's frame time delta)
      std::chrono::steady_clock::time_point last_present_time;
      float present_time_delta = -1.f;
      // "ViewModelConstants" (b11), written before each draw that reads them
      com_ptr<ID3D11Buffer> view_model_constants;
      // The meshes the rigid view model VS drew this frame (index count, first index, vertex offset), and a copy of the per-view b2 of
      // the first of those draws, for the highlight VS
      std::vector<std::array<int64_t, 3>> relative_projection_meshes;
      com_ptr<ID3D11Buffer> relative_projection_view;
      // The camera position (the per-view b2's c13) of the last camera pass and the one before it, w 0 if unknown. "eye_updated": this
      // frame's camera pass ran.
      std::array<float, 4> eye = {};
      std::array<float, 4> previous_eye = {};
      bool eye_updated = false;
      // GPU copies of this frame's camera pass b2 and b0, and its motion vectors view, for the camera motion PS. "camera_motion_ready":
      // copied this frame.
      com_ptr<ID3D11Buffer> camera_view_copy;
      com_ptr<ID3D11Buffer> camera_motion_copy;
      com_ptr<ID3D11RenderTargetView> motion_vectors_rtv;
      bool camera_motion_ready = false;
      // The instance worlds of the rigid world item draws ("BindInstanceWorlds"): a dynamic structured buffer of "LumaInstanceWorlds", two per
      // instance (one per hook table), grown as needed. "instance_worlds_bound": its VS slot holds an SRV to clear
      com_ptr<ID3D11Buffer> instance_worlds;
      com_ptr<ID3D11ShaderResourceView> instance_worlds_srv;
      uint32_t instance_worlds_capacity = 0;
      bool instance_worlds_bound = false;
      // The fans' cb0 rows 0..3, copied after each fan's first draw of a frame, two copies by frame parity. Keyed by the hash of the pixel
      // shader and the fan's world rows (fans sharing a material can turn at their own rate), or of the pixel shader alone without a live
      // instance record. Entries not drawn for two frames are dropped at present.
      struct FanRotations
      {
         std::array<com_ptr<ID3D11Buffer>, 2> buffers;
         std::array<uint32_t, 2> frames = {UINT32_MAX, UINT32_MAX};
      };
      std::unordered_map<size_t, FanRotations> fan_rotations;

      // Luma SMAA and RCAS ("RunPostTonemapAA"). "smaa_active" and "t2x_active": latched at present for the frame being drawn, with
      // T2x's jitter phase of that frame (-1: none, 1x). "smaa_drawn": it ran on this frame's tonemap, so the game's SMAA passes are
      // skipped. The camera pass's depth view (its t0) feeds the predication, a view of the motion vectors T2x.
      bool smaa_active = false;
      bool t2x_active = false;
      int t2x_phase = -1;
      bool smaa_drawn = false;
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11ShaderResourceView> motion_vectors_srv;
      // A view of the tonemap's target to snapshot it, recreated when the target changes
      com_ptr<ID3D11ShaderResourceView> tonemap_target_srv;
      // The gamma 2.2 snapshot SMAA reads, the linear one RCAS alone reads, SMAA's output before RCAS, the predication edge-ness
      TextureViews smaa_gamma_input;
      TextureViews rcas_input;
      TextureViews smaa_output;
      TextureViews smaa_predication;
      SMAAT2xFrames t2x_frames;
      // The frame of the last run, for "IDLE_RELEASE_FRAMES"
      uint32_t smaa_frame = 0;

      // The HDR post process's scene grade curves, dequantized ("DequantizeCurves", 256 x 1 R16G16B16A16_FLOAT), and the frame of the
      // last run, for "IDLE_RELEASE_FRAMES"
      TextureViews dequantized_curves;
      uint32_t curves_frame = 0;

      // XeGTAO scratch at the AO target's size: the R32F view depth pyramid (XE_GTAO_DEPTH_MIP_LEVELS) with a view from mip 1 and the
      // half resolution main pass's R8G8 AO + edges at mip 1's size, the R8G8 AO + edges ping-pong, the R16G16_FLOAT (AO, view Z)
      // history ping-pong (created on the first frame SR accumulates), and views of the G-buffer normals and of the motion vectors,
      // recreated when their texture changes
      struct GTAOScratch
      {
         com_ptr<ID3D11Texture2D> depth_mips;
         com_ptr<ID3D11ShaderResourceView> depth_mips_srv;
         com_ptr<ID3D11ShaderResourceView> depth_mips_half_srv;
         std::array<com_ptr<ID3D11UnorderedAccessView>, 5> depth_mip_uavs;
         TextureViews half_working;
         std::array<TextureViews, 2> working;
         std::array<TextureViews, 2> history;
         uint32_t history_index = 0;          // The one written last
         uint32_t history_frame = UINT32_MAX; // FrameIndex of that write: the history restarts unless it was the previous frame
         com_ptr<ID3D11Buffer> temporal_cb;   // "LumaGTAOTemporal" (b10)
         com_ptr<ID3D11ShaderResourceView> normals_srv;
         com_ptr<ID3D11ShaderResourceView> motion_vectors_srv;
#if DEVELOPMENT
         // The game's AO target (blur Y's u0) of the last run, for the MCP
         com_ptr<ID3D11UnorderedAccessView> output_uav;
#endif
      } gtao_scratch;
      uint32_t gtao_last_frame = 0; // FrameIndex of XeGTAO's last run, for "IDLE_RELEASE_FRAMES"
      bool gtao_succeeded = false;  // On the last run: the native HBAO passes before blur Y are skipped while true
      // FrameIndex whose skipped HBAO passes found the XeGTAO shaders still compiled (a reload may have unloaded them since blur Y)
      uint32_t gtao_shaders_checked_frame = UINT32_MAX;
      // This frame's G-buffer RT2 (1_RGB10A2_NRM, view space normals), captured from the first G-buffer draw, dropped at present
      com_ptr<ID3D11Resource> gtao_normals;

      // The camera of the previous frame
      const std::array<float, 4>& PreviousEye() const
      {
         return eye_updated ? previous_eye : eye;
      }

      void ReleaseReactiveMasks()
      {
         draws_mask = {};
         reactive_mask = {};
         transparency_mask = {};
         masks_ready = false;
      }
   };

   ChromeEngineGameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<ChromeEngineGameDeviceData*>(device_data.game);
   }

   constexpr const wchar_t* ENGINE_MODULE_NAME = L"engine_x64_rwdi.dll";

   // The signature's matches in an engine module's executable sections (engine_x64_rwdi.dll or rd3d11_x64_rwdi.dll). The exe is a
   // SteamStub launcher without the renderer.
   std::vector<std::byte*> FindInEngineCode(const std::byte* base, std::span<const System::BytePattern> signature)
   {
      const auto* dos_header = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
      const auto* nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos_header->e_lfanew);
      std::vector<std::byte*> matches;
      const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt_headers);
      for (WORD i = 0; i < nt_headers->FileHeader.NumberOfSections; ++i, ++section)
      {
         if ((section->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0)
            continue;
         matches.append_range(System::ScanMemoryForPattern(base + section->VirtualAddress, section->Misc.VirtualSize, signature));
      }
      return matches;
   }

   // The target of a rip-relative operand (lea/mov [rip+disp32], call rel32) whose 4 displacement bytes end the instruction
   std::byte* GetRipTarget(std::byte* displacement)
   {
      int32_t offset = 0;
      std::memcpy(&offset, displacement, sizeof(offset));
      return displacement + sizeof(offset) + offset;
   }

   // "view" is a view of "resource" (false without a view): the views below are recreated when their resource changes
   bool ViewIsOn(ID3D11View* view, ID3D11Resource* resource)
   {
      if (view == nullptr)
         return false;
      com_ptr<ID3D11Resource> view_resource;
      view->GetResource(&view_resource);
      return view_resource.get() == resource;
   }

   // A snapshot of "source" (a pooled constant buffer the game uploads again later) into "copy", recreated at its size. False if it
   // couldn't be created.
   bool CopyConstantBuffer(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ID3D11Buffer* source, com_ptr<ID3D11Buffer>* copy)
   {
      D3D11_BUFFER_DESC desc;
      source->GetDesc(&desc);
      D3D11_BUFFER_DESC copy_desc = {};
      if (*copy)
      {
         (*copy)->GetDesc(&copy_desc);
      }
      if (copy_desc.ByteWidth != desc.ByteWidth)
      {
         copy->reset();
         const D3D11_BUFFER_DESC new_desc = {.ByteWidth = desc.ByteWidth, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
         if (FAILED(native_device->CreateBuffer(&new_desc, nullptr, &*copy)))
            return false;
      }
      native_device_context->CopyResource(copy->get(), source);
      return true;
   }

   // The bound blend state's RT0 blend, zeroed (blending off) without one
   D3D11_RENDER_TARGET_BLEND_DESC GetRT0Blend(ID3D11DeviceContext* native_device_context)
   {
      com_ptr<ID3D11BlendState> blend_state;
      native_device_context->OMGetBlendState(&blend_state, nullptr, nullptr);
      D3D11_BLEND_DESC blend_desc = {};
      if (blend_state)
      {
         blend_state->GetDesc(&blend_desc);
      }
      return blend_desc.RenderTarget[0];
   }

   // A native patch's or hook's state, registered with the MCP as a counter ("value"). 0 is the enum's first state (NotAttempted).
   template <typename E>
   struct StateCounter
   {
      uint32_t value = 0;

      StateCounter& operator=(E state)
      {
         value = uint32_t(state);
         return *this;
      }
      bool operator==(E state) const
      {
         return value == uint32_t(state);
      }
   };

   // A "sub reg, 2 / cmp [r8 + 58h], reg" of BoneHistoryPatch's readers
   struct ComparePatch
   {
      size_t frame_offset; // The "sub" immediate
      size_t stamp_offset; // The "cmp" displacement
   };

   // How "MenuOptionAA" calls the AA option setter and the functions its body calls
   enum class MenuOptionAAVariant : uint8_t
   {
      BOOL_IN_CL, // SetMenuOptionAA(bool); FindVar(name, type table, 1); GetVarPtr(block, slot, 4) gives the int
      BOOL_IN_DL, // SetMenuOptionAA(unused, bool) (rcx is only passed through to FindVar, which overwrites it unread); FindVar(unused,
                  // name, type table, 1); GetBuffer(block) gives the storage {data, size}, the int at data + slot
   };

   // What differs between the engine builds of the games: the code signatures of every native patch and hook (engine_x64_rwdi.dll,
   // rd3d11_x64_rwdi.dll for the gamma ramp), the offsets they read and write, and the motion vector tables generated from the build's
   // shader caches (DeadIsland/ and DyingLight/). The comments of each namespace below describe the shared logic.
   struct EngineBuild
   {
      const char* name;
      std::span<const System::BytePattern> engine_frame_signature;
      size_t engine_frame_game_offset; // Of the "mov rax, [rip + game]" displacement
      std::span<const System::BytePattern> gamma_signature;
      std::span<const System::BytePattern> jitter_signature;
      std::span<const System::BytePattern> menu_aa_signature;
      size_t menu_aa_name_offset;       // Of the "lea [rip + variable name]" displacement
      size_t menu_aa_value_call_offset; // The "call" of GetVarPtr or GetBuffer
      MenuOptionAAVariant menu_aa_variant;
      std::span<const System::BytePattern> bone_commit_signature;
      std::span<const System::BytePattern> bone_palette_signature;
      std::span<const System::BytePattern> bone_rigid_signature;
      ComparePatch bone_palette_patch;
      ComparePatch bone_rigid_patch;
      std::span<const System::BytePattern> rigid_vm_signature;
      size_t rigid_vm_hook_offset;
      std::span<const System::BytePattern> rigid_vm_function_signature;
      ptrdiff_t rigid_vm_signature_offset_in_function;
      // The frame RigidViewModelHook reads (rbp-relative, so tied to the prologue): the item list (DrawInstanced's spilled second
      // argument, 16-byte entries, the item at +8) and the 64-byte records as copied into the block
      uintptr_t rigid_vm_items_offset;
      uintptr_t rigid_vm_records_offset;
      std::span<const System::BytePattern> morph_signature;
      std::span<const System::BytePattern> resolution_reader_signature;
      std::span<const uint32_t> camera_motion_ps;
      std::span<const uint32_t> rigid_world_vs;
      std::span<const uint32_t> rigid_world_wind_vs;
      std::span<const uint32_t> viewmodel_skinned_vs;
      std::span<const uint32_t> viewmodel_camera_cancel_ps;
      std::span<const uint32_t> viewmodel_rigid_vs;
      std::span<const std::span<const uint32_t>> motion_splice_templates;
      std::span<const MotionSpliceShader> motion_splice_shaders;
   };

   // Dead Island DE and Riptide DE (the same .text)
   namespace DeadIslandEngine
   {
      // DrawMeshElement's PREV_MODEL_XFORM rule (RVA 0x48C522)
      constexpr std::array<System::BytePattern, 36> ENGINE_FRAME_SIGNATURE = {
         0x4D, 0x8B, 0x48, 0x50,                                               // mov r9, [r8 + 50h] (previous worlds)
         0x41, 0x81, 0xE3, 0xFF, 0x0F, 0x00, 0x00,                             // and r11d, 0FFFh (node index)
         0x4D, 0x85, 0xC9,                                                     // test r9, r9
         0x74, System::ANY,                                                    // je
         0x48, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY, // mov rax, [rip + game]
         0x8B, 0x88, 0xF8, 0x00, 0x00, 0x00,                                   // mov ecx, [rax + 0F8h]
         0x83, 0xE9, System::ANY,                                              // sub ecx, 2 (1 patched)
         0x41, 0x39, 0x48, System::ANY};                                       // cmp [r8 + 58h], ecx (5Ch patched)
      // rd3d11's RSetGamma (RVA 0xB6C0)
      constexpr std::array<System::BytePattern, 19> GAMMA_SIGNATURE = {
         0x40, 0x55,                                     // push rbp
         0x41, 0x54,                                     // push r12
         0x41, 0x55,                                     // push r13
         0x48, 0x8D, 0xAC, 0x24, 0x10, 0xC0, 0xFF, 0xFF, // lea rbp, [rsp - 3FF0h] (DXGI_GAMMA_CONTROL on the stack)
         0xB8, 0xF0, 0x40, 0x00, 0x00};                  // mov eax, 40F0h (stack probe size)
      // The table at RVA 0xA2C4B0
      constexpr std::array<System::BytePattern, 32> JITTER_SIGNATURE = {
         0x48, 0x8D, 0x0D, System::ANY, System::ANY, System::ANY, System::ANY, // lea rcx, [rip + table]
         0x48, 0x99,                                                           // cqo
         0x66, 0x0F, 0x6E, 0xC3,                                               // movd xmm0, ebx
         0x83, 0xE0, 0x01,                                                     // and eax, 1
         0x48, 0x33, 0xC2,                                                     // xor rax, rdx
         0x48, 0x2B, 0xC2,                                                     // sub rax, rdx
         0x33, 0xD2,                                                           // xor edx, edx
         0x0F, 0x5B, 0xC0,                                                     // cvtdq2ps xmm0, xmm0
         0xF3, 0x0F, 0x10, 0x14, 0xC1};                                        // movss xmm2, [rcx + rax * 8]
      // The AO (RVA 0x70D520), motion blur (0x70D5C0) and AA (0x70D660) setters
      constexpr std::array<System::BytePattern, 34> MENU_AA_SIGNATURE = {
         0x48, 0x89, 0x74, 0x24, 0x10,                                         // mov [rsp + 10h], rsi
         0x57,                                                                 // push rdi
         0x48, 0x83, 0xEC, 0x20,                                               // sub rsp, 20h
         0x48, 0x8B, 0x15, System::ANY, System::ANY, System::ANY, System::ANY, // mov rdx, [rip + variable manager]
         0x0F, 0xB6, 0xF9,                                                     // movzx edi, cl
         0x48, 0x8D, 0x0D, System::ANY, System::ANY, System::ANY, System::ANY, // lea rcx, [rip + variable name]
         0x48, 0x81, 0xC2, 0x28, 0x01, 0x00, 0x00};                            // add rdx, 128h
      // The pose commit (inside RVA 0x487F90)
      constexpr std::array<System::BytePattern, 58> BONE_COMMIT_SIGNATURE = {
         0x48, 0x8B, 0x4B, 0x50,                                               // mov rcx, [rbx + 50h]
         0x48, 0x85, 0xC9,                                                     // test rcx, rcx
         0x74, 0x2E,                                                           // je +2Eh (to the skip target)
         0x8B, 0x43, 0x10,                                                     // mov eax, [rbx + 10h] (hooked)
         0x48, 0x8B, 0x53, 0x18,                                               // mov rdx, [rbx + 18h]
         0x4C, 0x8D, 0x04, 0x40,                                               // lea r8, [rax + rax * 2]
         0x49, 0xC1, 0xE0, 0x04,                                               // shl r8, 4
         0x49, 0xC1, 0xE8, 0x04,                                               // shr r8, 4
         0xE8, System::ANY, System::ANY, System::ANY, System::ANY,             // call (copy)
         0x8B, 0x43, 0x5C,                                                     // mov eax, [rbx + 5Ch]
         0x89, 0x43, 0x58,                                                     // mov [rbx + 58h], eax
         0x48, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY, // mov rax, [rip + game] (EngineFrame)
         0x8B, 0x88, 0xF8, 0x00, 0x00, 0x00,                                   // mov ecx, [rax + 0F8h]
         0x89, 0x4B, 0x5C,                                                     // mov [rbx + 5Ch], ecx
         0x45, 0x33, 0xDB};                                                    // xor r11d, r11d (the skip target)
      // The palette builder (RVA 0x48C280) and DrawMeshElement's rigid previous world (RVA 0x48C51A)
      constexpr std::array<System::BytePattern, 41> BONE_PALETTE_SIGNATURE = {
         0x4D, 0x8B, 0x58, 0x50, 0x4C, 0x8B, 0xF8, 0x41, 0x81, 0xE1, 0xFF, 0x0F, 0x00, 0x00, 0x4D, 0x85, 0xDB, 0x74, 0x23, 0x48, 0x8B, 0x0D,
         System::ANY, System::ANY, System::ANY, System::ANY, 0x8B, 0x91, 0xF8, 0x00, 0x00, 0x00, 0x83, 0xEA, 0x02, 0x41, 0x39, 0x50, 0x58, 0x75, 0x0D};
      constexpr std::array<System::BytePattern, 46> BONE_RIGID_SIGNATURE = {
         0x4C, 0x8B, 0x46, 0x20, 0x44, 0x8B, 0x5E, 0x28, 0x4D, 0x8B, 0x48, 0x50, 0x41, 0x81, 0xE3, 0xFF, 0x0F, 0x00, 0x00, 0x4D, 0x85, 0xC9, 0x74, 0x23,
         0x48, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY, 0x8B, 0x88, 0xF8, 0x00, 0x00, 0x00, 0x83, 0xE9, 0x02, 0x41, 0x39, 0x48, 0x58, 0x75, 0x0D};
      // CMesh::DrawInstanced (RVA 0x48C880)
      constexpr std::array<System::BytePattern, 50> RIGID_VM_SIGNATURE = {
         0x48, 0x8B, 0x0D, System::ANY, System::ANY, System::ANY, System::ANY, // mov rcx, [rip + renderer]
         0x48, 0x8B, 0xD7,                                                     // mov rdx, rdi
         0x48, 0x8B, 0x01,                                                     // mov rax, [rcx]
         0xFF, 0x90, 0x88, 0x03, 0x00, 0x00,                                   // call [rax + 388h] (unmap the records' block)
         0x4C, 0x8B, 0xBD, 0x60, 0x23, 0x00, 0x00,                             // mov r15, [rbp + 2360h]
         0x8B, 0x44, 0x24, 0x40,                                               // mov eax, [rsp + 40h] (hooked: the block's offset)
         0x48, 0x8B, 0x95, 0x68, 0x23, 0x00, 0x00,                             // mov rdx, [rbp + 2368h]
         0xF3, 0x44, 0x0F, 0x11, 0x54, 0x24, 0x30,                             // movss [rsp + 30h], xmm10
         0x4D, 0x8B, 0x17,                                                     // mov r10, [r15]
         0xC1, 0xE8, 0x06};                                                    // shr eax, 6 (first instance)
      constexpr std::array<System::BytePattern, 34> RIGID_VM_FUNCTION_SIGNATURE = {
         0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, // mov [rsp + 18h], rbx / rdx / rcx
         0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,                         // push rbp ... r15
         0x48, 0x8D, 0xAC, 0x24, 0xE0, 0xDC, 0xFF, 0xFF};                                          // lea rbp, [rsp - 2320h]
      // BuildMorphConsts (RVA 0x726CE0)
      constexpr std::array<System::BytePattern, 27> MORPH_SIGNATURE = {
         0x40, 0x53, 0x57, 0x41, 0x54, 0x41, 0x55, // push rbx, rdi, r12, r13
         0x48, 0x83, 0xEC, 0x38,                   // sub rsp, 38h
         0x33, 0xDB,                               // xor ebx, ebx
         0x49, 0x8B, 0xF9,                         // mov rdi, r9 (weights)
         0x4C, 0x8B, 0xE2,                         // mov r12, rdx (context)
         0x4C, 0x8B, 0xE9,                         // mov r13, rcx (entity)
         0x4D, 0x85, 0xC9,                         // test r9, r9
         0x0F, 0x84};                              // je
      // The video settings reader's "Resolution" branch (RVA 0x2353A5, after its "lea rdx, [rip + "Resolution"]")
      constexpr std::array<System::BytePattern, 55> RESOLUTION_READER_SIGNATURE = {
         0x48, 0x8B, 0x45, 0x70,       // mov rax, [rbp + 70h] (the first argument)
         0x83, 0x78, 0x10, 0x00,       // cmp dword ptr [rax + 10h], 0
         0x75, 0x05,                   // jne
         0x8B, 0x48, 0x28,             // mov ecx, [rax + 28h]
         0xEB, 0x02,                   // jmp
         0x33, 0xC9,                   // xor ecx, ecx
         0x89, 0x0F,                   // mov [rdi], ecx (hooked: the width)
         0x48, 0x8B, 0x4D, 0x70,       // mov rcx, [rbp + 70h]
         0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
         0x48, 0x8B, 0x49, 0x08,       // mov rcx, [rcx + 8] (the next argument)
         0xFF, 0xC8,                   // dec eax
         0x48, 0x85, 0xC9,             // test rcx, rcx
         0x74, 0x14,                   // je
         0x85, 0xC0,                   // test eax, eax
         0x75, 0xF1,                   // jne
         0x39, 0x41, 0x10,             // cmp [rcx + 10h], eax
         0x75, 0x0B,                   // jne
         0x8B, 0x41, 0x28,             // mov eax, [rcx + 28h]
         0x89, 0x47, 0x04,             // mov [rdi + 4], eax (hooked: the height)
         0xE9};                        // jmp
   } // namespace DeadIslandEngine

   // Dying Light ("DLEE" build)
   namespace DyingLightEngine
   {
      // DrawMeshElement's PREV_MODEL_XFORM rule (RVA 0x48B490)
      constexpr std::array<System::BytePattern, 42> ENGINE_FRAME_SIGNATURE = {
         0x4C, 0x8B, 0x46, 0x20,                                               // mov r8, [rsi + 20h] (skeleton state)
         0x8B, 0x56, 0x28,                                                     // mov edx, [rsi + 28h]
         0x81, 0xE2, 0xFF, 0x0F, 0x00, 0x00,                                   // and edx, 0FFFh (node index)
         0x4D, 0x8B, 0x48, 0x50,                                               // mov r9, [r8 + 50h] (previous worlds)
         0x4D, 0x85, 0xC9,                                                     // test r9, r9
         0x74, System::ANY,                                                    // je
         0x48, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY, // mov rax, [rip + game]
         0x8B, 0x88, 0xF8, 0x00, 0x00, 0x00,                                   // mov ecx, [rax + 0F8h]
         0x83, 0xE9, System::ANY,                                              // sub ecx, 2 (1 patched)
         0x41, 0x39, 0x48, System::ANY};                                       // cmp [r8 + 58h], ecx (5Ch patched)
      // rd3d11's RSetGamma (RVA 0x3BB50)
      constexpr std::array<System::BytePattern, 16> GAMMA_SIGNATURE = {
         0x40, 0x55,                                     // push rbp
         0x53,                                           // push rbx
         0x48, 0x8D, 0xAC, 0x24, 0x18, 0xC0, 0xFF, 0xFF, // lea rbp, [rsp - 3FE8h] (DXGI_GAMMA_CONTROL on the stack)
         0xB8, 0xE8, 0x40, 0x00, 0x00};                  // mov eax, 40E8h (stack probe size)
      // The table at RVA 0xA14C90, read by the view's projection jitter (RVA 0x7A5A30)
      constexpr std::array<System::BytePattern, 32> JITTER_SIGNATURE = {
         0x48, 0x8D, 0x0D, System::ANY, System::ANY, System::ANY, System::ANY, // lea rcx, [rip + table]
         0x66, 0x0F, 0x6E, 0xC3,                                               // movd xmm0, ebx
         0x48, 0x99,                                                           // cqo
         0x0F, 0x5B, 0xC0,                                                     // cvtdq2ps xmm0, xmm0
         0x83, 0xE0, 0x01,                                                     // and eax, 1
         0x48, 0x33, 0xC2,                                                     // xor rax, rdx
         0x48, 0x2B, 0xC2,                                                     // sub rax, rdx
         0x33, 0xD2,                                                           // xor edx, edx
         0xF3, 0x0F, 0x10, 0x14, 0xC1};                                        // movss xmm2, [rcx + rax * 8]
      // The AO (RVA 0x752820), motion blur (0x7528D0) and AA (0x752980) setters
      constexpr std::array<System::BytePattern, 34> MENU_AA_SIGNATURE = {
         0x48, 0x89, 0x5C, 0x24, 0x10,                                          // mov [rsp + 10h], rbx
         0x57,                                                                  // push rdi
         0x48, 0x83, 0xEC, 0x20,                                                // sub rsp, 20h
         0x4C, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY,  // mov r8, [rip + variable manager]
         0x0F, 0xB6, 0xDA,                                                      // movzx ebx, dl
         0x49, 0x81, 0xC0, 0x28, 0x01, 0x00, 0x00,                              // add r8, 128h
         0x48, 0x8D, 0x15, System::ANY, System::ANY, System::ANY, System::ANY}; // lea rdx, [rip + variable name]
      // The pose commit (RVA 0x486BF4): as Dead Island's up to the skip target
      constexpr std::array<System::BytePattern, 62> BONE_COMMIT_SIGNATURE = {
         0x48, 0x8B, 0x4B, 0x50,                                               // mov rcx, [rbx + 50h]
         0x48, 0x85, 0xC9,                                                     // test rcx, rcx
         0x74, 0x2E,                                                           // je +2Eh (to the skip target)
         0x8B, 0x43, 0x10,                                                     // mov eax, [rbx + 10h] (hooked)
         0x48, 0x8B, 0x53, 0x18,                                               // mov rdx, [rbx + 18h]
         0x4C, 0x8D, 0x04, 0x40,                                               // lea r8, [rax + rax * 2]
         0x49, 0xC1, 0xE0, 0x04,                                               // shl r8, 4
         0x49, 0xC1, 0xE8, 0x04,                                               // shr r8, 4
         0xE8, System::ANY, System::ANY, System::ANY, System::ANY,             // call (copy)
         0x8B, 0x43, 0x5C,                                                     // mov eax, [rbx + 5Ch]
         0x89, 0x43, 0x58,                                                     // mov [rbx + 58h], eax
         0x48, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY, // mov rax, [rip + game] (EngineFrame)
         0x8B, 0x88, 0xF8, 0x00, 0x00, 0x00,                                   // mov ecx, [rax + 0F8h]
         0x89, 0x4B, 0x5C,                                                     // mov [rbx + 5Ch], ecx
         0x44, 0x8B, 0x43, 0x10,                                               // mov r8d, [rbx + 10h] (the skip target)
         0x45, 0x33, 0xD2};                                                    // xor r10d, r10d
      // The palette builder (RVA 0x48B1E0) and DrawMeshElement's rigid previous world (RVA 0x48B490)
      constexpr std::array<System::BytePattern, 31> BONE_PALETTE_SIGNATURE = {
         0x4D, 0x8B, 0x50, 0x50, 0x4D, 0x85, 0xD2, 0x74, 0x23, 0x48, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY,
         0x8B, 0x88, 0xF8, 0x00, 0x00, 0x00, 0x83, 0xE9, 0x02, 0x41, 0x39, 0x48, 0x58, 0x75, 0x0D};
      constexpr std::array<System::BytePattern, 44> BONE_RIGID_SIGNATURE = {
         0x4C, 0x8B, 0x46, 0x20, 0x8B, 0x56, 0x28, 0x81, 0xE2, 0xFF, 0x0F, 0x00, 0x00, 0x4D, 0x8B, 0x48, 0x50, 0x4D, 0x85, 0xC9, 0x74, 0x23,
         0x48, 0x8B, 0x05, System::ANY, System::ANY, System::ANY, System::ANY, 0x8B, 0x88, 0xF8, 0x00, 0x00, 0x00, 0x83, 0xE9, 0x02, 0x41, 0x39, 0x48, 0x58, 0x75, 0x0D};
      // CMesh::DrawInstanced (RVA 0x48B7D0). The hook offset is also the target of the failed allocation's branch, which skips the copy
      // and the unmap: the hook sees offset UINT32_MAX then.
      constexpr std::array<System::BytePattern, 42> RIGID_VM_SIGNATURE = {
         0x48, 0x8B, 0x0D, System::ANY, System::ANY, System::ANY, System::ANY, // mov rcx, [rip + renderer]
         0x48, 0x8B, 0xD7,                                                     // mov rdx, rdi
         0x4C, 0x8B, 0x01,                                                     // mov r8, [rcx]
         0x41, 0xFF, 0x90, 0x88, 0x03, 0x00, 0x00,                             // call [r8 + 388h] (unmap the records' block)
         0x8B, 0x44, 0x24, 0x40,                                               // mov eax, [rsp + 40h] (hooked: the block's offset)
         0x45, 0x8D, 0x4D, 0x01,                                               // lea r9d, [r13 + 1]
         0x4C, 0x8B, 0x16,                                                     // mov r10, [rsi]
         0x4C, 0x8D, 0x45, 0xC0,                                               // lea r8, [rbp - 40h]
         0x48, 0x8B, 0x95, 0x78, 0x23, 0x00, 0x00};                            // mov rdx, [rbp + 2378h] (the item list)
      constexpr std::array<System::BytePattern, 34> RIGID_VM_FUNCTION_SIGNATURE = {
         0x48, 0x89, 0x5C, 0x24, 0x18, 0x48, 0x89, 0x54, 0x24, 0x10, 0x48, 0x89, 0x4C, 0x24, 0x08, // mov [rsp + 18h], rbx / rdx / rcx
         0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,                         // push rbp ... r15
         0x48, 0x8D, 0xAC, 0x24, 0xD0, 0xDC, 0xFF, 0xFF};                                          // lea rbp, [rsp - 2330h]
      // BuildMorphConsts (RVA 0x76D1F0)
      constexpr std::array<System::BytePattern, 27> MORPH_SIGNATURE = {
         0x40, 0x53, 0x57, 0x41, 0x55, 0x41, 0x57, // push rbx, rdi, r13, r15
         0x48, 0x83, 0xEC, 0x38,                   // sub rsp, 38h
         0x33, 0xDB,                               // xor ebx, ebx
         0x49, 0x8B, 0xF9,                         // mov rdi, r9 (weights)
         0x4C, 0x8B, 0xFA,                         // mov r15, rdx (context)
         0x4C, 0x8B, 0xE9,                         // mov r13, rcx (entity)
         0x4D, 0x85, 0xC9,                         // test r9, r9
         0x0F, 0x84};                              // je
      // The video settings reader's "Resolution" branch (RVA 0x23D9F6): as Dead Island's with rsi for rbp, and the second argument's
      // "mov rcx" after the "mov eax, 1"
      constexpr std::array<System::BytePattern, 55> RESOLUTION_READER_SIGNATURE = {
         0x48, 0x8B, 0x46, 0x70,       // mov rax, [rsi + 70h] (the first argument)
         0x83, 0x78, 0x10, 0x00,       // cmp dword ptr [rax + 10h], 0
         0x75, 0x05,                   // jne
         0x8B, 0x48, 0x28,             // mov ecx, [rax + 28h]
         0xEB, 0x02,                   // jmp
         0x33, 0xC9,                   // xor ecx, ecx
         0x89, 0x0F,                   // mov [rdi], ecx (hooked: the width)
         0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
         0x48, 0x8B, 0x4E, 0x70,       // mov rcx, [rsi + 70h]
         0x48, 0x8B, 0x49, 0x08,       // mov rcx, [rcx + 8] (the next argument)
         0xFF, 0xC8,                   // dec eax
         0x48, 0x85, 0xC9,             // test rcx, rcx
         0x74, 0x14,                   // je
         0x85, 0xC0,                   // test eax, eax
         0x75, 0xF1,                   // jne
         0x39, 0x41, 0x10,             // cmp [rcx + 10h], eax
         0x75, 0x0B,                   // jne
         0x8B, 0x41, 0x28,             // mov eax, [rcx + 28h]
         0x89, 0x47, 0x04,             // mov [rdi + 4], eax (hooked: the height)
         0xE9};                        // jmp
   } // namespace DyingLightEngine

   constexpr EngineBuild DEAD_ISLAND_BUILD = {
      .name = "Dead Island",
      .engine_frame_signature = DeadIslandEngine::ENGINE_FRAME_SIGNATURE,
      .engine_frame_game_offset = 0x13,
      .gamma_signature = DeadIslandEngine::GAMMA_SIGNATURE,
      .jitter_signature = DeadIslandEngine::JITTER_SIGNATURE,
      .menu_aa_signature = DeadIslandEngine::MENU_AA_SIGNATURE,
      .menu_aa_name_offset = 23,
      .menu_aa_value_call_offset = 0x56,
      .menu_aa_variant = MenuOptionAAVariant::BOOL_IN_CL,
      .bone_commit_signature = DeadIslandEngine::BONE_COMMIT_SIGNATURE,
      .bone_palette_signature = DeadIslandEngine::BONE_PALETTE_SIGNATURE,
      .bone_rigid_signature = DeadIslandEngine::BONE_RIGID_SIGNATURE,
      .bone_palette_patch = {.frame_offset = 0x22, .stamp_offset = 0x26},
      .bone_rigid_patch = {.frame_offset = 0x27, .stamp_offset = 0x2B},
      .rigid_vm_signature = DeadIslandEngine::RIGID_VM_SIGNATURE,
      .rigid_vm_hook_offset = 26,
      .rigid_vm_function_signature = DeadIslandEngine::RIGID_VM_FUNCTION_SIGNATURE,
      .rigid_vm_signature_offset_in_function = 0x4E2,
      .rigid_vm_items_offset = 0x2368,
      .rigid_vm_records_offset = 0x2B0,
      .morph_signature = DeadIslandEngine::MORPH_SIGNATURE,
      .resolution_reader_signature = DeadIslandEngine::RESOLUTION_READER_SIGNATURE,
      .camera_motion_ps = DeadIsland::SHADER_HASHES_CAMERA_MOTION_PS,
      .rigid_world_vs = DeadIsland::SHADER_HASHES_RIGID_WORLD_VS,
      .rigid_world_wind_vs = DeadIsland::SHADER_HASHES_RIGID_WORLD_WIND_VS,
      .viewmodel_skinned_vs = DeadIsland::SHADER_HASHES_VIEWMODEL_SKINNED_VS,
      .viewmodel_camera_cancel_ps = DeadIsland::SHADER_HASHES_VIEWMODEL_CAMERA_CANCEL_PS,
      .viewmodel_rigid_vs = DeadIsland::SHADER_HASHES_VIEWMODEL_RIGID_VS,
      .motion_splice_templates = DeadIsland::MOTION_SPLICE_TEMPLATES,
      .motion_splice_shaders = DeadIsland::MOTION_SPLICE_SHADERS,
   };

   constexpr EngineBuild DYING_LIGHT_BUILD = {
      .name = "Dying Light",
      .engine_frame_signature = DyingLightEngine::ENGINE_FRAME_SIGNATURE,
      .engine_frame_game_offset = 0x19,
      .gamma_signature = DyingLightEngine::GAMMA_SIGNATURE,
      .jitter_signature = DyingLightEngine::JITTER_SIGNATURE,
      .menu_aa_signature = DyingLightEngine::MENU_AA_SIGNATURE,
      .menu_aa_name_offset = 0x1E,
      .menu_aa_value_call_offset = 0x53,
      .menu_aa_variant = MenuOptionAAVariant::BOOL_IN_DL,
      .bone_commit_signature = DyingLightEngine::BONE_COMMIT_SIGNATURE,
      .bone_palette_signature = DyingLightEngine::BONE_PALETTE_SIGNATURE,
      .bone_rigid_signature = DyingLightEngine::BONE_RIGID_SIGNATURE,
      .bone_palette_patch = {.frame_offset = 0x18, .stamp_offset = 0x1C},
      .bone_rigid_patch = {.frame_offset = 0x25, .stamp_offset = 0x29},
      .rigid_vm_signature = DyingLightEngine::RIGID_VM_SIGNATURE,
      .rigid_vm_hook_offset = 20,
      .rigid_vm_function_signature = DyingLightEngine::RIGID_VM_FUNCTION_SIGNATURE,
      .rigid_vm_signature_offset_in_function = 0x4CD,
      .rigid_vm_items_offset = 0x2378,
      .rigid_vm_records_offset = 0x2C0,
      .morph_signature = DyingLightEngine::MORPH_SIGNATURE,
      .resolution_reader_signature = DyingLightEngine::RESOLUTION_READER_SIGNATURE,
      .camera_motion_ps = DyingLight::SHADER_HASHES_CAMERA_MOTION_PS,
      .rigid_world_vs = DyingLight::SHADER_HASHES_RIGID_WORLD_VS,
      .rigid_world_wind_vs = DyingLight::SHADER_HASHES_RIGID_WORLD_WIND_VS,
      .viewmodel_skinned_vs = DyingLight::SHADER_HASHES_VIEWMODEL_SKINNED_VS,
      .viewmodel_camera_cancel_ps = DyingLight::SHADER_HASHES_VIEWMODEL_CAMERA_CANCEL_PS,
      .viewmodel_rigid_vs = DyingLight::SHADER_HASHES_VIEWMODEL_RIGID_VS,
      .motion_splice_templates = DyingLight::MOTION_SPLICE_TEMPLATES,
      .motion_splice_shaders = DyingLight::MOTION_SPLICE_SHADERS,
   };

   constexpr std::array<const EngineBuild*, 2> ENGINE_BUILDS = {&DEAD_ISLAND_BUILD, &DYING_LIGHT_BUILD};
   // The running game's build, null if unknown or not probed yet: then every native patch and hook stays off and no shader is spliced
   const EngineBuild* g_engine_build = nullptr;
   bool g_engine_build_probed = false;
   uint32_t g_engine_build_number = 0; // "ce.engine_build": 0 unknown, else its "ENGINE_BUILDS" index + 1
   // The single matches of the build's probe signatures, reused by "EngineFrame::Find" and "MorphHook::Install"
   std::byte* g_engine_frame_match = nullptr;
   std::byte* g_morph_function = nullptr;

   // The build whose probe signatures (the engine frame rule and the morph constant builder, each proven unique to its build and absent
   // from the other) each match once in engine_x64_rwdi.dll; the motion vector lists follow it. Once, at the add-on load
   // ("ResolutionPatch", Development) or the first device creation.
   void SelectEngineBuild()
   {
      if (g_engine_build_probed)
         return;
      g_engine_build_probed = true;
      auto* const base = reinterpret_cast<std::byte*>(GetModuleHandleW(ENGINE_MODULE_NAME));
      for (size_t i = 0; base != nullptr && i < ENGINE_BUILDS.size(); ++i)
      {
         const EngineBuild& build = *ENGINE_BUILDS[i];
         const std::vector<std::byte*> frame_matches = FindInEngineCode(base, build.engine_frame_signature);
         if (frame_matches.size() != 1)
            continue;
         const std::vector<std::byte*> morph_matches = FindInEngineCode(base, build.morph_signature);
         if (morph_matches.size() != 1)
            continue;
         g_engine_build = &build;
         g_engine_build_number = uint32_t(i + 1);
         g_engine_frame_match = frame_matches[0];
         g_morph_function = morph_matches[0];
         break;
      }
      if (g_engine_build == nullptr)
      {
         reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: unknown engine build, no engine patches or hooks and no spliced motion vectors");
         return;
      }
      reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: {} engine build", g_engine_build->name).c_str());
      shader_hashes_viewmodel_vs = {.vertex_shaders = {g_engine_build->viewmodel_skinned_vs.begin(), g_engine_build->viewmodel_skinned_vs.end()}};
      shader_hashes_viewmodel_camera_cancel_ps = {.pixel_shaders = {g_engine_build->viewmodel_camera_cancel_ps.begin(), g_engine_build->viewmodel_camera_cancel_ps.end()}};
      shader_hashes_viewmodel_rigid_vs = {.vertex_shaders = {g_engine_build->viewmodel_rigid_vs.begin(), g_engine_build->viewmodel_rigid_vs.end()}};
      shader_hashes_rigid_world_vs = {.vertex_shaders = {g_engine_build->rigid_world_vs.begin(), g_engine_build->rigid_world_vs.end()}};
      shader_hashes_camera_motion_ps = {.pixel_shaders = {g_engine_build->camera_motion_ps.begin(), g_engine_build->camera_motion_ps.end()}};
   }

   // The engine frame counter (game object + 0xF8): incremented between the update and the render. Read from DrawMeshElement's
   // PREV_MODEL_XFORM rule ("engine_frame_signature"), whose "sub" immediate and stamp displacement BoneHistoryPatch rewrites.
   namespace EngineFrame
   {
      std::byte* const* game = nullptr;

      // Before any patch or hook of the engine
      void Find()
      {
         if (game != nullptr)
            return;
         game = reinterpret_cast<std::byte* const*>(GetRipTarget(g_engine_frame_match + g_engine_build->engine_frame_game_offset));
      }

      uint32_t Get()
      {
         const std::byte* const object = *game;
         return (object ? *reinterpret_cast<const uint32_t*>(object + 0xF8) : 0);
      }
   } // namespace EngineFrame

   // The engine forwards the GammaFloat brightness option to the renderer's virtual at +0x230 (three inline call sites in CRenderer), rd3d11's
   // RSetGamma ("gamma_signature"), which sets it with IDXGIOutput::SetGammaControl (exclusive fullscreen only); no caller reads a
   // result. A "ret" at its entry keeps the hardware gamma ramp linear: the swapchain is scRGB and a ramp would bend HDR output.
   namespace GammaRampPatch
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Patched,
         ModuleNotLoaded,
         SignatureNotUnique, // No match or several: unknown renderer build
      };
      constexpr const wchar_t* RENDERER_MODULE_NAME = L"rd3d11_x64_rwdi.dll";

      StateCounter<State> state;
      std::byte* address = nullptr;
      uint8_t original_byte = 0;
      constexpr uint8_t RET = 0xC3;

      void Install()
      {
         if (state != State::NotAttempted)
            return;
         const auto* base = reinterpret_cast<const std::byte*>(GetModuleHandleW(RENDERER_MODULE_NAME));
         if (base == nullptr)
         {
            state = State::ModuleNotLoaded;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: rd3d11_x64_rwdi.dll not loaded, the gamma ramp stays active");
            return;
         }
         const std::vector<std::byte*> matches = FindInEngineCode(base, g_engine_build->gamma_signature);
         // The signature starts with the vanilla bytes, so a single match also proves them
         if (matches.size() != 1)
         {
            state = State::SignatureNotUnique;
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: the gamma ramp function signature matched {} times, not patched", matches.size()).c_str());
            return;
         }
         address = matches[0];
         original_byte = uint8_t(*address);
         if (System::PatchMemory(address, &RET, 1))
         {
            state = State::Patched;
            reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: gamma ramp patched at rd3d11_x64_rwdi.dll+0x{:X}", uintptr_t(address - base)).c_str());
         }
         else
         {
            address = nullptr;
            state = State::SignatureNotUnique;
         }
      }

      // Puts the vanilla byte back if the renderer module is still loaded and our "ret" is still there
      void Uninstall()
      {
         if (address == nullptr || GetModuleHandleW(RENDERER_MODULE_NAME) == nullptr)
            return;
         if (uint8_t(*address) == RET)
         {
            System::PatchMemory(address, &original_byte, 1);
         }
         address = nullptr;
         state = State::NotAttempted;
      }
   } // namespace GammaRampPatch

   // The import address table slot of "dll"!"function" in "module", null if it doesn't import it
   void** FindImportSlot(HMODULE module, const char* dll, const char* function)
   {
      auto* const base = reinterpret_cast<std::byte*>(module);
      const auto* dos_header = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
      const auto* nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos_header->e_lfanew);
      const IMAGE_DATA_DIRECTORY& imports = nt_headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
      if (imports.VirtualAddress == 0)
         return nullptr;
      for (auto* descriptor = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress); descriptor->Name != 0; ++descriptor)
      {
         if (_stricmp(reinterpret_cast<const char*>(base + descriptor->Name), dll) != 0 || descriptor->OriginalFirstThunk == 0)
            continue;
         const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + descriptor->OriginalFirstThunk);
         auto* const slots = reinterpret_cast<IMAGE_THUNK_DATA*>(base + descriptor->FirstThunk);
         for (size_t i = 0; names[i].u1.AddressOfData != 0; ++i)
         {
            if (IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal))
               continue;
            const auto* name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names[i].u1.AddressOfData);
            if (std::strcmp(name->Name, function) == 0)
               return reinterpret_cast<void**>(&slots[i].u1.Function);
         }
      }
      return nullptr;
   }

   // The engine renders every target at the Resolution it reads from video.scr, once at start (it has no render scale). Hooked, its
   // reader ("resolution_reader_signature") stores "g_render_scale" of it, so the engine renders smaller. The window, the swapchain and
   // video.scr keep the user's resolution (the output size): the window hooks below size the game window for it and map its client
   // size and mouse positions back to the render size the engine expects, and "ifile::printf" writes the output size when the engine
   // saves video.scr. Installed when the add-on loads, before the engine reads its settings, also at 100% (the hooks then map nothing).
   // Off in exclusive fullscreen, whose display mode would follow the render size. The scale is the start's: applied in game through
   // the engine's own video mode change, it left history buffers (shadows) at the old size. The menu's resolution changes go through
   // that change ("CVideoSettings::Update" applies a pending mode when its flag is set) and keep the scale.
   namespace ResolutionPatch
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Patched,
         ExclusiveFullscreen, // video.scr has "Fullscreen()"
         ModuleNotLoaded,
         SignatureNotUnique, // Unknown engine build
         HookFailed,
      };
      // In "resolution_reader_signature", the same in both builds: "mov [rdi], ecx" (width) and "mov [rdi + 4], eax" (height)
      constexpr size_t WIDTH_STORE_OFFSET = 0x11;
      constexpr size_t HEIGHT_STORE_OFFSET = 0x33;
      constexpr const char* GAME_WINDOW_CLASS = "techland_game_class";
      constexpr const wchar_t* GAME_WINDOW_CLASS_WIDE = L"techland_game_class";
      // A window size within this many pixels over the render size is the render size plus the window frame
      constexpr int MAX_WINDOW_FRAME = 100;

      // "CVideoSettings::Update" (all builds): "mov rax, [rcx]; call [rax + 28h]; cmp byte ptr [this + flag], 0; mov [this + 0Ch], al;
      // je; mov rcx, this; mov byte ptr [this + flag], 0; call ApplyChanges", "this" in rdi (DI/DIR, flag 2Fh) or rbx (DL, 3Fh)
      constexpr std::array<System::BytePattern, 23> VIDEO_SETTINGS_UPDATE_SIGNATURE = {
         0x48, 0x8B, 0x01,                     // mov rax, [rcx]
         0xFF, 0x50, 0x28,                     // call [rax + 28h]
         0x80, System::ANY, System::ANY, 0x00, // cmp byte ptr [this + flag], 0
         0x88, System::ANY, 0x0C,              // mov [this + 0Ch], al
         0x74, System::ANY,                    // je
         0x48, 0x8B, System::ANY,              // mov rcx, this
         0xC6, System::ANY, System::ANY, 0x00, // mov byte ptr [this + flag], 0
         0xE8};                                // call ApplyChanges
      constexpr size_t UPDATE_FLAG_MODRM_OFFSET = 7;
      constexpr size_t UPDATE_FLAG_OFFSET = 8;
      constexpr size_t UPDATE_APPLY_CHANGES_CALL_OFFSET = 22;
      // In "CVideoSettings::ApplyChanges", the pending mode's size checks: "cmp dword ptr [rsi + width], 10h" (the size "auto" below 16)
      constexpr std::array<System::BytePattern, 4> PENDING_WIDTH_CHECK = {0x83, 0x7E, System::ANY, 0x10};
      constexpr size_t APPLY_CHANGES_SCAN_SIZE = 0x200;
      constexpr uint32_t AUTO_SIZE_LIMIT = 16;

      StateCounter<State> state;
      // From the config at start: a scale applied while running left the engine's history buffers (shadows) at the old size
      std::atomic<float> scale = 1.f;

      // Written by the reader (the engine's thread), read by the window hooks and the render thread
      struct Sizes
      {
         std::shared_mutex mutex;
         uint32_t output_width = 0;
         uint32_t output_height = 0;
         uint32_t render_width = 0;
         uint32_t render_height = 0;
      } sizes;
      uint32_t reader_calls = 0;
      uint32_t window_resizes = 0; // Window sizes grown from the render size to the output size
      uint32_t swapchain_resizes = 0;
      uint32_t menu_resolution_changes = 0; // The game menu's resolution changes, made the new output size
      // "CVideoSettings" fields, from the engine's code ("VIDEO_SETTINGS_UPDATE_SIGNATURE")
      struct VideoSettingsLayout
      {
         uint8_t apply_flag_offset = 0;
         uint8_t pending_width_offset = 0; // The pending height follows it
         uint8_t this_register = 0;        // ModRM "rm" of "this" in "CVideoSettings::Update"
      } video_settings_layout;

      safetyhook::MidHook width_hook;
      safetyhook::MidHook height_hook;
      safetyhook::MidHook printf_hook;
      safetyhook::MidHook update_hook; // None: the game menu's resolution changes skip the render scale
      // The engine's import slots and their vanilla targets
      struct ImportHook
      {
         void** slot = nullptr;
         void* original = nullptr;
      };
      ImportHook create_window_a;
      ImportHook create_window_w;
      ImportHook get_client_rect;
      ImportHook engine_set_window_pos;
      ImportHook renderer_set_window_pos;
      HWND game_window = nullptr;
      WNDPROC original_window_proc = nullptr;

      struct SizeMap
      {
         uint32_t output_width;
         uint32_t output_height;
         uint32_t render_width;
         uint32_t render_height;
      };

      // Both sizes, or none while the reader hasn't run or at the output size
      std::optional<SizeMap> GetSizeMap()
      {
         const std::shared_lock lock(sizes.mutex);
         if (sizes.render_width == 0 || sizes.render_height == 0 || (sizes.render_width == sizes.output_width && sizes.render_height == sizes.output_height))
            return std::nullopt;
         return SizeMap{.output_width = sizes.output_width, .output_height = sizes.output_height, .render_width = sizes.render_width, .render_height = sizes.render_height};
      }

      uint32_t Scale(uint32_t output_size, float output_scale)
      {
         return uint32_t(std::lround(double(output_size) * double(output_scale))) & ~1u;
      }

      void WidthDetour(safetyhook::Context& context)
      {
         const uint32_t output_width = uint32_t(context.rcx);
         const uint32_t render_width = Scale(output_width, scale);
         {
            const std::unique_lock lock(sizes.mutex);
            sizes.output_width = output_width;
            sizes.render_width = render_width;
         }
         context.rcx = render_width;
         ++reader_calls;
      }

      void HeightDetour(safetyhook::Context& context)
      {
         const uint32_t output_height = uint32_t(context.rax);
         const uint32_t render_height = Scale(output_height, scale);
         {
            const std::unique_lock lock(sizes.mutex);
            sizes.output_height = output_height;
            sizes.render_height = render_height;
         }
         context.rax = render_height;
      }

      // "int ifile::printf(const char* format, ...)": the engine writes "Resolution(%i,%i)\r\n" with the render size (from the settings
      // it read, or from the renderer's mode); video.scr gets the output size
      void PrintfDetour(safetyhook::Context& context)
      {
         const auto* const format = reinterpret_cast<const char*>(context.rdx);
         if (format == nullptr || std::strcmp(format, "Resolution(%i,%i)\r\n") != 0)
            return;
         const std::optional<SizeMap> map = GetSizeMap();
         if (map && uint32_t(context.r8) == map->render_width && uint32_t(context.r9) == map->render_height)
         {
            context.r8 = map->output_width;
            context.r9 = map->output_height;
         }
      }

      // "CVideoSettings::Update" on the engine's thread, before it checks the apply flag ("this" = the video settings): the game menu's
      // new resolution becomes the new output size, and the pending mode its render size at the start's scale. The engine then
      // recreates its targets and saves video.scr (through "PrintfDetour").
      void UpdateDetour(safetyhook::Context& context)
      {
         uintptr_t video_settings_address = 0;
         switch (video_settings_layout.this_register)
         {
         case 3:
            video_settings_address = context.rbx;
            break;
         case 5:
            video_settings_address = context.rbp;
            break;
         case 6:
            video_settings_address = context.rsi;
            break;
         case 7:
            video_settings_address = context.rdi;
            break;
         default:
            return;
         }
         auto* const video_settings = reinterpret_cast<std::byte*>(video_settings_address);
         auto* const apply = reinterpret_cast<uint8_t*>(video_settings + video_settings_layout.apply_flag_offset);
         auto* const pending_size = reinterpret_cast<uint32_t*>(video_settings + video_settings_layout.pending_width_offset);

         const std::unique_lock lock(sizes.mutex);
         // Before the reader ran, or the menu's "auto" size (the engine picks the desktop's)
         if (sizes.output_width == 0 || sizes.output_height == 0 || pending_size[0] < AUTO_SIZE_LIMIT || pending_size[1] < AUTO_SIZE_LIMIT)
            return;
         if (*apply == 0 || (pending_size[0] == sizes.render_width && pending_size[1] == sizes.render_height))
            return;
         sizes.output_width = pending_size[0];
         sizes.output_height = pending_size[1];
         ++menu_resolution_changes;
         sizes.render_width = Scale(sizes.output_width, scale);
         sizes.render_height = Scale(sizes.output_height, scale);
         pending_size[0] = sizes.render_width;
         pending_size[1] = sizes.render_height;
         *apply = 1;
      }

      // The render size plus a window frame becomes the output size plus that frame. False if "width"/"height" aren't that.
      bool GrowWindowSize(int* width, int* height)
      {
         const std::optional<SizeMap> map = GetSizeMap();
         if (!map)
            return false;
         const int frame_width = *width - int(map->render_width);
         const int frame_height = *height - int(map->render_height);
         if (frame_width < 0 || frame_width >= MAX_WINDOW_FRAME || frame_height < 0 || frame_height >= MAX_WINDOW_FRAME)
            return false;
         *width = int(map->output_width) + frame_width;
         *height = int(map->output_height) + frame_height;
         ++window_resizes;
         return true;
      }

      // WM_WINDOWPOSCHANGING sizes and mouse positions: the window is the output size, the engine thinks in the render size
      LRESULT CALLBACK WindowProc(HWND window, UINT message, WPARAM w_param, LPARAM l_param)
      {
         if (message == WM_WINDOWPOSCHANGING)
         {
            const LRESULT result = CallWindowProcW(original_window_proc, window, message, w_param, l_param);
            auto* const position = reinterpret_cast<WINDOWPOS*>(l_param);
            if (position != nullptr && (position->flags & SWP_NOSIZE) == 0)
            {
               GrowWindowSize(&position->cx, &position->cy);
            }
            return result;
         }
         // Client positions: every mouse button and move message but the wheels (screen positions)
         const bool client_mouse_message = (message >= WM_MOUSEMOVE && message <= WM_MBUTTONDBLCLK) || (message >= WM_XBUTTONDOWN && message <= WM_XBUTTONDBLCLK);
         if (client_mouse_message)
         {
            if (const std::optional<SizeMap> map = GetSizeMap())
            {
               const int x = MulDiv(GET_X_LPARAM(l_param), int(map->render_width), int(map->output_width));
               const int y = MulDiv(GET_Y_LPARAM(l_param), int(map->render_height), int(map->output_height));
               l_param = MAKELPARAM(x, y);
            }
         }
         return CallWindowProcW(original_window_proc, window, message, w_param, l_param);
      }

      // The game window, created at the render size (plus its frame) by "CreateWindowExA"/"W": the output size, and its messages through
      // "WindowProc"
      bool IsGameWindowClass(const char* class_name)
      {
         // An atom, not a name
         if ((reinterpret_cast<uintptr_t>(class_name) >> 16) == 0)
            return false;
         return std::strcmp(class_name, GAME_WINDOW_CLASS) == 0;
      }

      bool IsGameWindowClass(const wchar_t* class_name)
      {
         if ((reinterpret_cast<uintptr_t>(class_name) >> 16) == 0)
            return false;
         return std::wcscmp(class_name, GAME_WINDOW_CLASS_WIDE) == 0;
      }

      void SubclassGameWindow(HWND window)
      {
         if (window == nullptr || game_window != nullptr)
            return;
         game_window = window;
         original_window_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WindowProc)));
      }

      HWND WINAPI CreateWindowExADetour(DWORD ex_style, LPCSTR class_name, LPCSTR window_name, DWORD style, int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param)
      {
         const bool is_game_window = IsGameWindowClass(class_name);
         if (is_game_window)
         {
            GrowWindowSize(&width, &height);
         }
         const HWND window = reinterpret_cast<decltype(&CreateWindowExA)>(create_window_a.original)(ex_style, class_name, window_name, style, x, y, width, height, parent, menu, instance, param);
         if (is_game_window)
         {
            SubclassGameWindow(window);
         }
         return window;
      }

      HWND WINAPI CreateWindowExWDetour(DWORD ex_style, LPCWSTR class_name, LPCWSTR window_name, DWORD style, int x, int y, int width, int height, HWND parent, HMENU menu, HINSTANCE instance, LPVOID param)
      {
         const bool is_game_window = IsGameWindowClass(class_name);
         if (is_game_window)
         {
            GrowWindowSize(&width, &height);
         }
         const HWND window = reinterpret_cast<decltype(&CreateWindowExW)>(create_window_w.original)(ex_style, class_name, window_name, style, x, y, width, height, parent, menu, instance, param);
         if (is_game_window)
         {
            SubclassGameWindow(window);
         }
         return window;
      }

      // The game window's client area as the engine expects it: the render size
      BOOL WINAPI GetClientRectDetour(HWND window, LPRECT rect)
      {
         const BOOL result = reinterpret_cast<decltype(&GetClientRect)>(get_client_rect.original)(window, rect);
         if (result == FALSE || rect == nullptr || window == nullptr || window != game_window)
            return result;
         if (const std::optional<SizeMap> map = GetSizeMap())
         {
            rect->right = rect->left + MulDiv(rect->right - rect->left, int(map->render_width), int(map->output_width));
            rect->bottom = rect->top + MulDiv(rect->bottom - rect->top, int(map->render_height), int(map->output_height));
         }
         return result;
      }

      BOOL WINAPI SetWindowPosDetour(HWND window, HWND insert_after, int x, int y, int width, int height, UINT flags)
      {
         if (window != nullptr && window == game_window && (flags & SWP_NOSIZE) == 0)
         {
            GrowWindowSize(&width, &height);
         }
         return reinterpret_cast<decltype(&SetWindowPos)>(engine_set_window_pos.original)(window, insert_after, x, y, width, height, flags);
      }

      bool HookImport(HMODULE module, const char* dll, const char* function, void* detour, ImportHook* hook)
      {
         void** const slot = (module != nullptr ? FindImportSlot(module, dll, function) : nullptr);
         if (slot == nullptr)
            return false;
         void* const original = *slot;
         if (!System::PatchMemory(slot, &detour, sizeof(detour), System::PatchMemoryType::Data))
            return false;
         *hook = {.slot = slot, .original = original};
         return true;
      }

      void UnhookImport(ImportHook* hook)
      {
         if (hook->slot != nullptr)
         {
            System::PatchMemory(hook->slot, &hook->original, sizeof(hook->original), System::PatchMemoryType::Data);
         }
         *hook = {};
      }

      // video.scr's "Fullscreen()" line (the declarations above the values start with "!"). False without the file.
      bool IsExclusiveFullscreen(const wchar_t* settings_folder)
      {
         PWSTR documents = nullptr;
         if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents)))
            return false;
         const std::filesystem::path path = std::filesystem::path(documents) / settings_folder / L"out" / L"settings" / L"video.scr";
         CoTaskMemFree(documents);
         std::ifstream file(path);
         std::string line;
         while (std::getline(file, line))
         {
            const size_t start = line.find_first_not_of(" \t");
            if (start != std::string::npos && line.compare(start, 12, "Fullscreen()") == 0)
               return true;
         }
         return false;
      }

      // Without it, the game menu's resolution changes skip the render scale
      void InstallUpdateHook(std::byte* engine)
      {
         const std::vector<std::byte*> updates = FindInEngineCode(engine, VIDEO_SETTINGS_UPDATE_SIGNATURE);
         if (updates.size() != 1)
         {
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: the video settings update signature matched {} times, the game menu's resolution changes skip the render scale", updates.size()).c_str());
            return;
         }
         std::byte* const update = updates[0];
         const uint8_t modrm = uint8_t(update[UPDATE_FLAG_MODRM_OFFSET]);
         const uint8_t this_register = modrm & 7;
         std::byte* const apply_changes = GetRipTarget(update + UPDATE_APPLY_CHANGES_CALL_OFFSET + 1);
         // The width check, then the height check 4 bytes further
         const std::vector<std::byte*> checks = System::ScanMemoryForPattern(apply_changes, APPLY_CHANGES_SCAN_SIZE, PENDING_WIDTH_CHECK);
         const bool layout_found = (modrm >> 6) == 1 && (this_register == 3 || this_register >= 5) && checks.size() >= 2 && uint8_t(checks[1][2]) == uint8_t(checks[0][2]) + 4;
         if (!layout_found)
         {
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: unknown video settings layout, the game menu's resolution changes skip the render scale");
            return;
         }
         video_settings_layout = {.apply_flag_offset = uint8_t(update[UPDATE_FLAG_OFFSET]), .pending_width_offset = uint8_t(checks[0][2]), .this_register = this_register};
         auto created = safetyhook::MidHook::create(update, &UpdateDetour);
         if (!created)
         {
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook the video settings update, the game menu's resolution changes skip the render scale");
            return;
         }
         update_hook = std::move(*created);
         reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: render scale changes in game (video settings update at engine_x64_rwdi.dll+0x{:X}, flag +0x{:X}, pending size +0x{:X})", uintptr_t(update - engine), video_settings_layout.apply_flag_offset, video_settings_layout.pending_width_offset).c_str());
      }

      // "settings_folder": the game's folder in Documents
      void Install(const wchar_t* settings_folder)
      {
         if (state != State::NotAttempted)
            return;
         // Core loads its settings later, at the first device
         int sr_user_type_i = int(sr_user_type);
         reshade::get_config_value(nullptr, NAME, "SRUserType", sr_user_type_i);
         // The full size without an upscaler (RS-SR-5)
         scale = (SR::UserType(sr_user_type_i) == SR::UserType::None ? 1.f : std::clamp(g_render_scale, MIN_RENDER_SCALE, 1.f));
         auto* const engine = reinterpret_cast<std::byte*>(GetModuleHandleW(ENGINE_MODULE_NAME));
         const HMODULE file_system = GetModuleHandleW(L"filesystem_x64_rwdi.dll");
         if (engine == nullptr || file_system == nullptr || g_engine_build == nullptr)
         {
            state = State::ModuleNotLoaded;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: the engine isn't loaded or its build is unknown, no render scale");
            return;
         }
         if (IsExclusiveFullscreen(settings_folder))
         {
            state = State::ExclusiveFullscreen;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: the game is set to exclusive fullscreen, no render scale (it needs Borderless or Windowed)");
            return;
         }
         const std::vector<std::byte*> readers = FindInEngineCode(engine, g_engine_build->resolution_reader_signature);
         auto* const printf_function = reinterpret_cast<std::byte*>(GetProcAddress(file_system, "?printf@ifile@fs@@QEAAHPEBDZZ"));
         if (readers.size() != 1 || printf_function == nullptr)
         {
            state = State::SignatureNotUnique;
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: the video settings reader signature matched {} times, no render scale", readers.size()).c_str());
            return;
         }
         auto width_created = safetyhook::MidHook::create(readers[0] + WIDTH_STORE_OFFSET, &WidthDetour);
         auto height_created = safetyhook::MidHook::create(readers[0] + HEIGHT_STORE_OFFSET, &HeightDetour);
         auto printf_created = safetyhook::MidHook::create(printf_function, &PrintfDetour);
         if (!width_created || !height_created || !printf_created)
         {
            state = State::HookFailed;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook the video settings reader, no render scale");
            return;
         }
         // The window first: the engine may read its settings any time from now on
         const HMODULE engine_module = reinterpret_cast<HMODULE>(engine);
         const bool window_hooked = HookImport(engine_module, "USER32.dll", "CreateWindowExA", reinterpret_cast<void*>(&CreateWindowExADetour), &create_window_a) && HookImport(engine_module, "USER32.dll", "CreateWindowExW", reinterpret_cast<void*>(&CreateWindowExWDetour), &create_window_w) && HookImport(engine_module, "USER32.dll", "GetClientRect", reinterpret_cast<void*>(&GetClientRectDetour), &get_client_rect) && HookImport(engine_module, "USER32.dll", "SetWindowPos", reinterpret_cast<void*>(&SetWindowPosDetour), &engine_set_window_pos);
         if (!window_hooked)
         {
            UnhookImport(&create_window_a);
            UnhookImport(&create_window_w);
            UnhookImport(&get_client_rect);
            UnhookImport(&engine_set_window_pos);
            state = State::HookFailed;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook the engine's window imports, no render scale");
            return;
         }
         // Dying Light's renderer sizes the window too (Dead Island's doesn't import SetWindowPos): the same detour, whose vanilla
         // function is the same USER32 export
         HookImport(GetModuleHandleW(GammaRampPatch::RENDERER_MODULE_NAME), "USER32.dll", "SetWindowPos", reinterpret_cast<void*>(&SetWindowPosDetour), &renderer_set_window_pos);
         width_hook = std::move(*width_created);
         height_hook = std::move(*height_created);
         printf_hook = std::move(*printf_created);
         state = State::Patched;
         reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: render scale {:.2f} (video settings reader at engine_x64_rwdi.dll+0x{:X})", scale.load(), uintptr_t(readers[0] - engine)).c_str());
         InstallUpdateHook(engine);
      }

      // The window procedure stays: the window may outlive the add-on only at process exit
      void Uninstall()
      {
         if (state != State::Patched)
            return;
         update_hook = {};
         width_hook = {};
         height_hook = {};
         printf_hook = {};
         if (GetModuleHandleW(ENGINE_MODULE_NAME) != nullptr)
         {
            UnhookImport(&create_window_a);
            UnhookImport(&create_window_w);
            UnhookImport(&get_client_rect);
            UnhookImport(&engine_set_window_pos);
         }
         if (GetModuleHandleW(GammaRampPatch::RENDERER_MODULE_NAME) != nullptr)
         {
            UnhookImport(&renderer_set_window_pos);
         }
         state = State::NotAttempted;
      }
   } // namespace ResolutionPatch

   // The engine's SMAA T2x jitter: 2 float2 pixel offsets in .data ("jitter_signature"), indexed by frame & 1 when the next frame's view
   // is set up, which adds (2 * x / width, 2 * y / height) * w to clip xy: applied pixel jitter (+y down) = (x, -y). Both entries get the
   // upscaler's or Luma SMAA T2x's jitter (none for SMAA 1x), written at present for the next frame.
   namespace JitterTable
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Vanilla,
         Patched,
         ModuleNotLoaded,
         SignatureNotUnique,
         VanillaMismatch, // Unknown values: an unknown engine build, never written
      };
      constexpr std::array<float, 4> VANILLA = {0.25f, -0.25f, -0.25f, 0.25f};

      StateCounter<State> state;
      float* table = nullptr;

      void Find()
      {
         if (state != State::NotAttempted)
            return;
         const auto* base = reinterpret_cast<const std::byte*>(GetModuleHandleW(ENGINE_MODULE_NAME));
         if (base == nullptr)
         {
            state = State::ModuleNotLoaded;
            return;
         }
         const std::vector<std::byte*> matches = FindInEngineCode(base, g_engine_build->jitter_signature);
         if (matches.size() != 1)
         {
            state = State::SignatureNotUnique;
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: the jitter table signature matched {} times, no DLAA/FSR jitter", matches.size()).c_str());
            return;
         }
         auto* const found_table = reinterpret_cast<float*>(GetRipTarget(matches[0] + 3));
         if (std::memcmp(found_table, VANILLA.data(), sizeof(VANILLA)) != 0)
         {
            state = State::VanillaMismatch;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: unknown jitter table values, no DLAA/FSR jitter");
            return;
         }
         table = found_table;
         state = State::Vanilla;
      }

      // "jitter" as applied (pixels, +y down)
      void Write(const std::array<float, 2>& jitter)
      {
         if (table == nullptr)
            return;
         const std::array<float, 4> values = {jitter[0], -jitter[1], jitter[0], -jitter[1]};
         std::memcpy(table, values.data(), sizeof(values));
         state = State::Patched;
      }

      void Restore()
      {
         if (state != State::Patched || GetModuleHandleW(ENGINE_MODULE_NAME) == nullptr)
            return;
         std::memcpy(table, VANILLA.data(), sizeof(VANILLA));
         state = State::Vanilla;
      }
   } // namespace JitterTable

   // The game's "SetMenuOptionAA" ("menu_aa_signature", "MenuOptionAAVariant"), which sets the script variable i_menu_option_aa: on, the
   // frame script draws SMAA T2x, applies the jitter table and draws the camera motion pass, the upscaler's and Luma SMAA's inputs. Forced
   // on while an upscaler or Luma SMAA is, then the user's value back.
   namespace MenuOptionAA
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Found,
         Forced,
         ModuleNotLoaded,
         SignatureNotUnique,
      };
      // The signature is shared by the AO, motion blur and AA setters, told apart by their variable name
      constexpr std::string_view VARIABLE_NAME = "i_menu_option_aa";
      constexpr uint32_t UNREAD = UINT32_MAX;

      StateCounter<State> state;
      std::byte* setter = nullptr;
      // The user's value, read before forcing it on, UNREAD if that failed (nothing is restored then)
      uint32_t original_value = UNREAD;

      void Find()
      {
         if (state != State::NotAttempted)
            return;
         const auto* base = reinterpret_cast<const std::byte*>(GetModuleHandleW(ENGINE_MODULE_NAME));
         if (base == nullptr)
         {
            state = State::ModuleNotLoaded;
            return;
         }
         const auto* nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
         const std::byte* const image_end = base + nt_headers->OptionalHeader.SizeOfImage;
         std::vector<std::byte*> aa_setters;
         for (std::byte* const match : FindInEngineCode(base, g_engine_build->menu_aa_signature))
         {
            const auto* const name = GetRipTarget(match + g_engine_build->menu_aa_name_offset);
            if (name >= base && name + VARIABLE_NAME.size() + 1 <= image_end && std::memcmp(name, VARIABLE_NAME.data(), VARIABLE_NAME.size() + 1) == 0)
            {
               aa_setters.push_back(match);
            }
         }
         if (aa_setters.size() != 1)
         {
            state = State::SignatureNotUnique;
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: the AA option setter matched {} times, AA isn't forced for DLAA/FSR", aa_setters.size()).c_str());
            return;
         }
         setter = aa_setters[0];
         state = State::Found;
      }

      // The variable as the setter's body finds it: FindVar(name, manager + 0x128, 1) gives its slot (+0x50), a provider's vcall (+0x48)
      // the variable block, then the int (GetVarPtr or GetBuffer, "MenuOptionAAVariant"). UNREAD if an instruction isn't the expected one,
      // a step returns null or the slot is out of range.
      uint32_t ReadValue()
      {
         const EngineBuild& build = *g_engine_build;
         constexpr std::array<uint8_t, 3> MOV_RCX_RIP = {0x48, 0x8B, 0x0D};
         if (setter[0x28] != std::byte{0xE8} || setter[build.menu_aa_value_call_offset] != std::byte{0xE8} || std::memcmp(setter + 0x35, MOV_RCX_RIP.data(), MOV_RCX_RIP.size()) != 0)
            return UNREAD;
         using GetBlockFunction = void* (*)(void* provider);
         const auto* const manager = *reinterpret_cast<const std::byte* const*>(GetRipTarget(setter + 0x0D));
         void* const provider = *reinterpret_cast<void* const*>(GetRipTarget(setter + 0x38));
         if (manager == nullptr || provider == nullptr)
            return UNREAD;
         const auto* const name = reinterpret_cast<const char*>(GetRipTarget(setter + build.menu_aa_name_offset));
         std::byte* const find_var = GetRipTarget(setter + 0x29);
         std::byte* const get_value = GetRipTarget(setter + build.menu_aa_value_call_offset + 1);
         const bool bool_in_cl = build.menu_aa_variant == MenuOptionAAVariant::BOOL_IN_CL;
         using FindVarFunction = const std::byte* (*)(const char* name, const void* type_table, int one);
         using FindVarShiftedFunction = const std::byte* (*)(void* unused, const char* name, const void* type_table, int one);
         const std::byte* descriptor = nullptr;
         if (bool_in_cl)
         {
            descriptor = reinterpret_cast<FindVarFunction>(find_var)(name, manager + 0x128, 1);
         }
         else
         {
            descriptor = reinterpret_cast<FindVarShiftedFunction>(find_var)(nullptr, name, manager + 0x128, 1);
         }
         if (descriptor == nullptr)
            return UNREAD;
         uint32_t slot = 0;
         std::memcpy(&slot, descriptor + 0x50, sizeof(slot));
         const GetBlockFunction get_block = (*reinterpret_cast<GetBlockFunction* const*>(provider))[0x48 / sizeof(void*)];
         void* const block = get_block(provider);
         if (block == nullptr)
            return UNREAD;
         if (bool_in_cl)
         {
            using GetVarPtrFunction = const int* (*)(void* block, uint32_t slot, int size);
            const int* const value = reinterpret_cast<GetVarPtrFunction>(get_value)(block, slot, 4);
            return (value ? uint32_t(*value) : UNREAD);
         }
         struct Buffer
         {
            std::byte* data;
            uint32_t size;
         };
         using GetBufferFunction = const Buffer* (*)(void* block);
         const Buffer* const buffer = reinterpret_cast<GetBufferFunction>(get_value)(block);
         if (buffer == nullptr || buffer->data == nullptr || uint64_t(slot) + sizeof(int) > buffer->size)
            return UNREAD;
         int value = 0;
         std::memcpy(&value, buffer->data + slot, sizeof(value));
         return uint32_t(value);
      }

      void CallSetter(bool value)
      {
         if (g_engine_build->menu_aa_variant == MenuOptionAAVariant::BOOL_IN_CL)
         {
            reinterpret_cast<void (*)(bool)>(setter)(value);
         }
         else
         {
            reinterpret_cast<void (*)(void* unused, bool)>(setter)(nullptr, value);
         }
      }

      // Every frame an upscaler or Luma SMAA is on (the setter only stores the value): the user's value is read once per forced period
      void Force()
      {
         if (state == State::Found)
         {
            original_value = ReadValue();
            state = State::Forced;
         }
         if (state == State::Forced)
         {
            CallSetter(true);
         }
      }

      void Restore()
      {
         if (state != State::Forced)
            return;
         if (original_value != UNREAD)
         {
            CallSetter(original_value != 0);
         }
         state = State::Found;
      }
   } // namespace MenuOptionAA

   // IModelObject::EnableMotionBlur(bool) (engine export, also called through the vtable): false clears the skeleton's
   // previous bones pointer (+0x50), so the palette builder writes the current bones as the previous ones too. The
   // spliced view model VS read those previous bones: every request becomes true.
   namespace EnableMotionBlurHook
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Hooked,
         ModuleNotLoaded,
         ExportNotFound, // Unknown engine build
         HookFailed,
      };
      constexpr const char* EXPORT_NAME = "?EnableMotionBlur@IModelObject@@UEAAX_N@Z";

      StateCounter<State> state;
      // Cumulative "false" requests (approximate: counted on whichever thread calls)
      uint32_t disable_requests = 0;
      safetyhook::InlineHook hook;

      void Detour(void* model_object, bool enable)
      {
         if (!enable)
         {
            ++disable_requests;
#if DEVELOPMENT
            // Log the first few callers, as module + RVA, to identify them
            static std::atomic<uint32_t> logged_callers = 0;
            if (logged_callers.fetch_add(1) < 8)
            {
               const void* const caller = _ReturnAddress();
               HMODULE caller_module = nullptr;
               char module_path[MAX_PATH] = "?";
               if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(caller), &caller_module))
               {
                  GetModuleFileNameA(caller_module, module_path, MAX_PATH);
               }
               const char* const separator = strrchr(module_path, '\\');
               const char* const module_name = (separator ? separator + 1 : module_path);
               reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: EnableMotionBlur(false) from {}+0x{:X}, forced to true", module_name, uintptr_t(caller) - uintptr_t(caller_module)).c_str());
            }
#endif
         }
         hook.call<void>(model_object, true);
      }

      void Install()
      {
         if (state != State::NotAttempted)
            return;
         const HMODULE engine = GetModuleHandleW(ENGINE_MODULE_NAME);
         if (engine == nullptr)
         {
            state = State::ModuleNotLoaded;
            return;
         }
         void* const target = reinterpret_cast<void*>(GetProcAddress(engine, EXPORT_NAME));
         if (target == nullptr)
         {
            state = State::ExportNotFound;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: IModelObject::EnableMotionBlur not exported, view models may lose their previous bones");
            return;
         }
         auto created = safetyhook::InlineHook::create(target, reinterpret_cast<void*>(&Detour));
         if (!created)
         {
            state = State::HookFailed;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook IModelObject::EnableMotionBlur, view models may lose their previous bones");
            return;
         }
         hook = std::move(*created);
         state = State::Hooked;
         reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: IModelObject::EnableMotionBlur hooked at engine_x64_rwdi.dll+0x{:X}", uintptr_t(target) - uintptr_t(engine)).c_str());
      }

      // Restores the original bytes while the engine module is still loaded
      void Uninstall()
      {
         if (state != State::Hooked || GetModuleHandleW(ENGINE_MODULE_NAME) == nullptr)
            return;
         hook = {};
         state = State::NotAttempted;
      }
   } // namespace EnableMotionBlurHook

   // Bink 1 ("BIK" magic) videos are limited-range BT.601 and Bink 2 ("KB2") full range, drawn by the same shaders (Dead Island ships
   // only Bink 2). The engine's CBinkDecoder opens both through bink2w64.dll's BinkOpen(path, 0x4400) with the real path: the detours
   // read each file's magic and keep the container of every open handle until its BinkClose.
   namespace BinkHook
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Hooked,
         ModuleNotLoaded,
         ExportNotFound, // Unknown Bink build
         HookFailed,
      };
      constexpr const wchar_t* MODULE_NAME = L"bink2w64.dll";
      constexpr uint32_t BINKFILEHANDLE = 0x800000; // BinkOpen flag: "name" is a file handle, not a path (unread: full range)

      struct OpenVideo
      {
         void* bink = nullptr;
         bool is_bink1 = false;
      };
      struct OpenVideos
      {
         std::shared_mutex mutex;
         std::vector<OpenVideo> videos; // In open order
      };

      StateCounter<State> state;
      OpenVideos open_videos;
      std::atomic<bool> logged_mixed_containers = false;
      safetyhook::InlineHook open_hook;
      safetyhook::InlineHook close_hook;

      void* OpenDetour(const char* name, uint32_t flags)
      {
         void* const bink = open_hook.call<void*>(name, flags);
         if (bink == nullptr || (flags & BINKFILEHANDLE) != 0)
            return bink;
         char magic[3] = {};
         std::ifstream(name, std::ios::binary).read(magic, sizeof(magic));
         const bool is_bink1 = std::memcmp(magic, "BIK", sizeof(magic)) == 0;
         const std::unique_lock lock(open_videos.mutex);
         open_videos.videos.push_back({.bink = bink, .is_bink1 = is_bink1});
         return bink;
      }

      void CloseDetour(void* bink)
      {
         {
            const std::unique_lock lock(open_videos.mutex);
            std::erase_if(open_videos.videos, [bink](const OpenVideo& video)
               { return video.bink == bink; });
         }
         close_hook.call<void>(bink);
      }

      // ponytail: the latest open video decides the range of every Bink draw; with two open videos of different containers the older one
      // decodes wrong. Map the planes' textures to their handle (BinkRegisterFrameBuffers) if the log line below ever appears.
      bool IsBink1()
      {
         bool is_bink1 = false;
         bool mixed_containers = false;
         {
            const std::shared_lock lock(open_videos.mutex);
            if (!open_videos.videos.empty())
            {
               is_bink1 = open_videos.videos.back().is_bink1;
               mixed_containers = std::ranges::any_of(open_videos.videos, [is_bink1](const OpenVideo& video)
                  { return video.is_bink1 != is_bink1; });
            }
         }
         if (mixed_containers && !logged_mixed_containers.exchange(true))
         {
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: Bink 1 and Bink 2 videos open at once, the latest one picks the range of all");
         }
         return is_bink1;
      }

      void Install()
      {
         if (state != State::NotAttempted)
            return;
         const HMODULE bink_module = GetModuleHandleW(MODULE_NAME);
         if (bink_module == nullptr)
         {
            state = State::ModuleNotLoaded;
            return;
         }
         void* const open = reinterpret_cast<void*>(GetProcAddress(bink_module, "BinkOpen"));
         void* const close = reinterpret_cast<void*>(GetProcAddress(bink_module, "BinkClose"));
         if (open == nullptr || close == nullptr)
         {
            state = State::ExportNotFound;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: BinkOpen/BinkClose not exported, every video decodes as full range");
            return;
         }
         auto created_open = safetyhook::InlineHook::create(open, reinterpret_cast<void*>(&OpenDetour));
         auto created_close = safetyhook::InlineHook::create(close, reinterpret_cast<void*>(&CloseDetour));
         if (!created_open || !created_close)
         {
            // The created one unhooks when it goes out of scope: both or none
            state = State::HookFailed;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook BinkOpen/BinkClose, every video decodes as full range");
            return;
         }
         close_hook = std::move(*created_close);
         open_hook = std::move(*created_open);
         state = State::Hooked;
      }

      // Restores the original bytes while the Bink module is still loaded
      void Uninstall()
      {
         if (state != State::Hooked || GetModuleHandleW(MODULE_NAME) == nullptr)
            return;
         open_hook = {};
         close_hook = {};
         {
            const std::unique_lock lock(open_videos.mutex);
            open_videos.videos.clear();
         }
         state = State::NotAttempted;
      }
   } // namespace BinkHook

   // The previous pose of skeleton states (S: +0x10 count, +0x18 the committed world rows, +0x50 the previous ones or null, +0x58 / +0x5C
   // the previous and last commit stamps, the frame counter at the update). The pose commit (once per dirty state per update) copies +0x18
   // to +0x50, and the palette builder and DrawMeshElement's rigid previous world take +0x50 only if "+0x58 == frame - 2" at render (the
   // counter increments between the update and the render): a skeleton committed every frame. The ones the engine animates every few
   // frames (distance and visibility throttling), the first moving frame after a rest and states committed twice in one update get no
   // motion. Patched, +0x50 is the pose rendered last frame (copied only by the first commit after a render), taken if the state was committed
   // this update ("+0x5C == frame - 1"), else the current one (unchanged pose: no motion). A state idle for longer than
   // "g_bone_history_max_gap" frames (fresh, respawned) gets a tagged stamp: no motion that frame. All three sites or none.
   namespace BoneHistoryPatch
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Patched,
         ModuleNotLoaded,
         SignatureNotUnique, // Unknown engine build
         HookFailed,
      };
      // The commit signature's hooked instruction and skip target, the same in both builds
      constexpr size_t COMMIT_HOOK_OFFSET = 9;
      constexpr size_t COMMIT_SKIP_OFFSET = 0x37;
      // The two readers' "sub reg, 2 / cmp [r8 + 58h], reg" ("bone_palette_patch", "bone_rigid_patch") are patched to "sub reg, 1 /
      // cmp [r8 + 5Ch], reg"
      constexpr uint32_t GAP_TAG = 0x80000000u;

      StateCounter<State> state;
      safetyhook::MidHook hook;
      std::byte* skip_target = nullptr;
      std::array<std::byte*, 2> compare_sites = {};

      // After this thread won the state (exclusive) and found +0x50: rbx = S, rcx = +0x50
      void Detour(safetyhook::Context& context)
      {
         auto* const skeleton = reinterpret_cast<std::byte*>(context.rbx);
         const uint32_t frame = EngineFrame::Get();
         auto* const stamp = reinterpret_cast<uint32_t*>(skeleton + 0x5C);
         const uint32_t last = *stamp & ~GAP_TAG;
         if (last != frame)
         {
            const uint32_t count = *reinterpret_cast<const uint32_t*>(skeleton + 0x10);
            std::memcpy(reinterpret_cast<void*>(context.rcx), *reinterpret_cast<const void* const*>(skeleton + 0x18), size_t(count) * 0x30);
            *reinterpret_cast<uint32_t*>(skeleton + 0x58) = *stamp;
            const bool gap = frame - last > uint32_t(g_bone_history_max_gap);
            *stamp = (gap ? (frame | GAP_TAG) : frame);
            if (gap)
            {
               g_engine_thread_counters.bone_history_gap_commits.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
               g_engine_thread_counters.bone_history_commits.fetch_add(1, std::memory_order_relaxed);
            }
         }
         else
         {
            g_engine_thread_counters.bone_history_repeat_commits.fetch_add(1, std::memory_order_relaxed);
         }
         context.rip = reinterpret_cast<uintptr_t>(skip_target);
      }

      void WriteCompare(std::byte* site, const ComparePatch& patch, uint8_t frame_delta, uint8_t stamp_offset)
      {
         System::PatchMemory(site + patch.frame_offset, &frame_delta, 1);
         System::PatchMemory(site + patch.stamp_offset, &stamp_offset, 1);
      }

      void Install()
      {
         if (state != State::NotAttempted)
            return;
         auto* const base = reinterpret_cast<std::byte*>(GetModuleHandleW(ENGINE_MODULE_NAME));
         if (base == nullptr)
         {
            state = State::ModuleNotLoaded;
            return;
         }
         const std::vector<std::byte*> commits = FindInEngineCode(base, g_engine_build->bone_commit_signature);
         const std::vector<std::byte*> palettes = FindInEngineCode(base, g_engine_build->bone_palette_signature);
         const std::vector<std::byte*> rigids = FindInEngineCode(base, g_engine_build->bone_rigid_signature);
         if (EngineFrame::game == nullptr || commits.size() != 1 || palettes.size() != 1 || rigids.size() != 1)
         {
            state = State::SignatureNotUnique;
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: bone history signatures matched {}/{}/{} times, skeletons keep the vanilla previous pose rule", commits.size(), palettes.size(), rigids.size()).c_str());
            return;
         }
         skip_target = commits[0] + COMMIT_SKIP_OFFSET;
         // The hook first: the readers' new rule needs the commit's
         auto created = safetyhook::MidHook::create(commits[0] + COMMIT_HOOK_OFFSET, &Detour);
         if (!created)
         {
            state = State::HookFailed;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook the skeleton pose commit, skeletons keep the vanilla previous pose rule");
            return;
         }
         hook = std::move(*created);
         compare_sites = {palettes[0], rigids[0]};
         WriteCompare(palettes[0], g_engine_build->bone_palette_patch, 1, 0x5C);
         WriteCompare(rigids[0], g_engine_build->bone_rigid_patch, 1, 0x5C);
         state = State::Patched;
         reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: skeleton previous pose rule patched (commit at engine_x64_rwdi.dll+0x{:X})", uintptr_t(commits[0] + COMMIT_HOOK_OFFSET - base)).c_str());
      }

      // The readers' vanilla compares first (they need the vanilla commit's stamps), then the hook, while the engine module is loaded
      void Uninstall()
      {
         if (state != State::Patched || GetModuleHandleW(ENGINE_MODULE_NAME) == nullptr)
            return;
         WriteCompare(compare_sites[0], g_engine_build->bone_palette_patch, 2, 0x58);
         WriteCompare(compare_sites[1], g_engine_build->bone_rigid_patch, 2, 0x58);
         hook = {};
         state = State::NotAttempted;
      }

      // DrawMeshElement's rule for a state, at render, as the readers apply it
      bool HasPreviousPose(const std::byte* skeleton, uint32_t frame)
      {
         if (state == State::Patched)
            return *reinterpret_cast<const uint32_t*>(skeleton + 0x5C) == frame - 1;
         return *reinterpret_cast<const uint32_t*>(skeleton + 0x58) == frame - 2;
      }
   } // namespace BoneHistoryPatch

   // CMesh::DrawInstanced ("rigid_vm_function_signature") writes one 64-byte record per rigid instanced item (rows 0..2 = TEXCOORD4..6,
   // its world 3x4) on its stack, copies them into the engine's dynamic vertex buffer at a bump-allocated offset and draws record k with
   // StartInstanceLocation = offset / 64 + k. The items are skeleton nodes, so the engine keeps their previous world like the bones', but
   // never uploads it: a mid hook right after the copy stores {current, previous} per record slot, which the rigid view model draws pass
   // to their VS.
   namespace RigidViewModelHook
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Hooked,
         ModuleNotLoaded,
         SignatureNotUnique, // Unknown engine build
         HookFailed,
      };
      // "rigid_vm_signature" (hooked at "rigid_vm_hook_offset") is "rigid_vm_signature_offset_in_function" bytes after DrawInstanced's prologue
      // ("rigid_vm_function_signature"), whose frame layout the hook reads. "TABLE_SLOTS": the records kept per dynamic vertex buffer
      // (a 4 MiB buffer), the ones past it get no motion of their own, as in vanilla.
      constexpr uint32_t TABLE_SLOTS = 1u << 16;
      // The game thread runs ahead of the render thread, so the record of a draw was written a frame or two before the engine frame read
      // at the draw. Older entries belong to a draw that no longer goes through the hook (its slot reused by an unhooked path): a static
      // item would still match their current rows bit for bit and get their stale previous world.
      constexpr uint32_t MAX_RECORD_AGE = 2;

      struct InstanceRows
      {
         std::array<float, 12> current = {};
         std::array<float, 12> previous = {};
         uint32_t frame = 0; // The engine frame of the write
         bool written = false;
      };

      StateCounter<State> state;
      safetyhook::MidHook hook;
      // One table per engine dynamic vertex buffer (CRenderer + 0x480 selects the one the records go to; the engine alternates them per
      // frame), indexed by record slot. Slots are unique within a buffer until the engine reuses it, so the job threads write disjoint
      // entries with plain stores and no lock; the draws that read an entry come after the engine stored and drew its record.
      std::array<std::unique_ptr<InstanceRows[]>, 2> tables;
      std::byte* const* renderer = nullptr;

      // "entry" holds a record the hook wrote for a draw at engine frame "frame" ("MAX_RECORD_AGE")
      bool IsLive(const InstanceRows& entry, uint32_t frame)
      {
         return entry.written && frame - entry.frame <= MAX_RECORD_AGE;
      }

      void Detour(safetyhook::Context& context)
      {
         g_engine_thread_counters.rigid_vm_hook_calls.fetch_add(1, std::memory_order_relaxed);
         const auto read_pointer = [](const std::byte* address)
         {
            return *reinterpret_cast<const std::byte* const*>(address);
         };
         // UINT32_MAX: the block wasn't allocated, its records aren't drawn
         const uint32_t offset = *reinterpret_cast<const uint32_t*>(context.rsp + 0x40);
         const std::byte* const renderer_object = *renderer;
         if (offset == UINT32_MAX || renderer_object == nullptr)
            return;
         static std::once_flag logged_capacity;
         std::call_once(logged_capacity, [&]()
            {
               const uint32_t capacity = *reinterpret_cast<const uint32_t*>(renderer_object + 0x45C);
               reshade::log::message(capacity / 64 > TABLE_SLOTS ? reshade::log::level::warning : reshade::log::level::info,
                  std::format("Chrome Engine Luma: engine dynamic vertex buffer of {} bytes ({} instance slots, {} kept), mode {}", capacity, capacity / 64, TABLE_SLOTS, *reinterpret_cast<const uint32_t*>(renderer_object + 0x440)).c_str()); });
         auto& table = tables[*reinterpret_cast<const uint32_t*>(renderer_object + 0x480) & 1];
         // ebx: the block's size (record count << 6)
         const uint32_t count = uint32_t(context.rbx) >> 6;
         const std::byte* const items = read_pointer(reinterpret_cast<const std::byte*>(context.rbp + g_engine_build->rigid_vm_items_offset));
         const auto* const records = reinterpret_cast<const float*>(context.rbp + g_engine_build->rigid_vm_records_offset);
         const uint32_t frame = EngineFrame::Get();
         uint32_t written = 0;
         for (uint32_t k = 0; k < count && offset / 64 + k < TABLE_SLOTS; ++k)
         {
            InstanceRows& entry = table[offset / 64 + k];
            std::memcpy(entry.current.data(), records + k * 16, sizeof(entry.current));
            entry.previous = entry.current;
            // The item's scene graph node "*(*(item + 0x18) + 0x20)": skeleton state at +0x20, node index in the low 12 bits of +0x28
            const std::byte* const item = read_pointer(items + 8 + 16 * size_t(k));
            const std::byte* const owner = (item ? read_pointer(item + 0x18) : nullptr);
            const std::byte* const node = (owner ? read_pointer(owner + 0x20) : nullptr);
            const std::byte* const skeleton = (node ? read_pointer(node + 0x20) : nullptr);
            if (skeleton)
            {
               // The previous worlds (+0x50) if DrawMeshElement takes them ("BoneHistoryPatch::HasPreviousPose"), else none
               const std::byte* const previous_worlds = read_pointer(skeleton + 0x50);
               if (previous_worlds && BoneHistoryPatch::HasPreviousPose(skeleton, frame))
               {
                  const uint32_t node_index = *reinterpret_cast<const uint32_t*>(node + 0x28) & 0xFFF;
                  std::memcpy(entry.previous.data(), previous_worlds + node_index * 0x30, sizeof(entry.previous));
               }
            }
            entry.frame = frame;
            entry.written = true;
            ++written;
         }
         g_engine_thread_counters.rigid_vm_slots_written.fetch_add(written, std::memory_order_relaxed);
      }

      void Install()
      {
         if (state != State::NotAttempted)
            return;
         auto* const base = reinterpret_cast<std::byte*>(GetModuleHandleW(ENGINE_MODULE_NAME));
         if (base == nullptr)
         {
            state = State::ModuleNotLoaded;
            return;
         }
         const std::vector<std::byte*> sites = FindInEngineCode(base, g_engine_build->rigid_vm_signature);
         const std::vector<std::byte*> functions = FindInEngineCode(base, g_engine_build->rigid_vm_function_signature);
         if (sites.size() != 1 || functions.size() != 1 || EngineFrame::game == nullptr || sites[0] - functions[0] != g_engine_build->rigid_vm_signature_offset_in_function)
         {
            state = State::SignatureNotUnique;
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: instanced draw signatures matched {}/{} times, rigid view models move like world-static items", sites.size(), functions.size()).c_str());
            return;
         }
         renderer = reinterpret_cast<std::byte* const*>(GetRipTarget(sites[0] + 3));
         // Before the hook: it runs on the job threads as soon as it's in
         for (auto& table : tables)
         {
            table = std::make_unique<InstanceRows[]>(TABLE_SLOTS);
         }
         auto created = safetyhook::MidHook::create(sites[0] + g_engine_build->rigid_vm_hook_offset, &Detour);
         if (!created)
         {
            state = State::HookFailed;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook the instanced draw, rigid view models move like world-static items");
            return;
         }
         hook = std::move(*created);
         state = State::Hooked;
         reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: instanced draw hooked at engine_x64_rwdi.dll+0x{:X}", uintptr_t(sites[0] + g_engine_build->rigid_vm_hook_offset - base)).c_str());
      }

      // Restores the original bytes while the engine module is still loaded. The tables stay: a job thread may still be in the detour.
      void Uninstall()
      {
         if (state != State::Hooked || GetModuleHandleW(ENGINE_MODULE_NAME) == nullptr)
            return;
         hook = {};
         state = State::NotAttempted;
      }
   } // namespace RigidViewModelHook

   // BuildMorphConsts ("morph_signature", single caller DrawMeshElement): writes a morphed mesh element's active blend shapes as
   // (target offset, weight) pairs from CONST register 15 (the VS's cb0[4..]) and their register count into INT_CONST 0 (cb0[3].x). The
   // engine keeps no previous weights, so the detour rebuilds it with them: the union of the targets active this frame and the last one
   // (current weights, the absent ones 0: the stock VS of every pass sums the same shape), then the previous weights of the same targets
   // in the same order right after, and INT_CONST 0 .y = 1 ("LumaMorph" of Luma_CE_MotionTemplates.hlsl reads them; 0: none, the
   // morph doesn't move).
   namespace MorphHook
   {
      enum class State : uint32_t
      {
         NotAttempted,
         Hooked,
         ModuleNotLoaded,
         NoEngineFrame, // "EngineFrame::Find" found no game object
         HookFailed,
      };
      // The engine's register file: 64 pairs at most (32 registers, the VS's cb0[4..35]); weights of magnitude 0.001 or less are skipped
      constexpr uint32_t MAX_PAIRS = 64;
      constexpr float MIN_WEIGHT = 0.001f;
      // An element unseen for this many engine frames is dropped (its object went away)
      constexpr uint32_t MAX_IDLE_FRAMES = 240;
      // Previous weights older than this many engine frames are stale (the element wasn't drawn in between)
      constexpr uint32_t MAX_PREVIOUS_AGE = 2;

      struct MorphPair
      {
         uint32_t offset = 0; // The target's, in vertices
         float weight = 0.f;
      };
      using Pairs = std::vector<MorphPair>;
      struct Element
      {
         uint32_t frame = 0;
         Pairs current;
         Pairs previous;
         bool has_previous = false;
      };

      StateCounter<State> state;
      safetyhook::InlineHook hook;
      std::shared_mutex elements_mutex;
      // By (weights, element, LOD): the weights array belongs to one model instance
      std::map<std::tuple<const float*, uint32_t, uint32_t>, Element> elements;
      uint32_t last_prune_frame = 0;

      // The engine context's virtuals BuildMorphConsts calls
      float* GetConstRegister(void* context, int reg)
      {
         return (*reinterpret_cast<float* (***)(void*, int)>(context))[0xC0 / 8](context, reg);
      }
      void SetVertexBuffer(void* context, int slot, uint64_t buffer)
      {
         (*reinterpret_cast<void (***)(void*, int, uint64_t)>(context))[0x70 / 8](context, slot, buffer);
      }
      void SetIntConstant(void* context, int reg, int x, int y, int z, int w)
      {
         (*reinterpret_cast<void (***)(void*, int, int, int, int, int)>(context))[0xB8 / 8](context, reg, x, y, z, w);
      }

      void Detour(std::byte* entity, void* context, uint32_t element, const float* weights, uint32_t lod)
      {
         const auto read = [](const std::byte* address, size_t offset)
         {
            return *reinterpret_cast<const std::byte* const*>(address + offset);
         };
         const std::byte* const elements_array = (weights ? read(read(entity, 0xC8), 8) : nullptr);
         const std::byte* const element_data = (elements_array ? elements_array + size_t(element) * 0xD0 : nullptr);
         if (!element_data || lod >= *reinterpret_cast<const uint8_t*>(element_data + 0xCA))
         {
            SetIntConstant(context, 0, 0, 0, 1, 0);
            return;
         }
         // The LOD: target count, target -> weight index remap, target stride in vertices
         const std::byte* const lod_data = read(element_data, 0x80) + size_t(lod) * 0x20;
         const uint32_t targets = *reinterpret_cast<const uint32_t*>(lod_data + 0x14);
         const auto* const remap = reinterpret_cast<const uint16_t*>(read(lod_data, 0x08));
         const uint32_t target_stride = *reinterpret_cast<const uint32_t*>(lod_data + 0x10);
         Pairs current;
         for (uint32_t i = 0; i < targets && current.size() < MAX_PAIRS; ++i)
         {
            const float weight = weights[remap[i]];
            if (std::abs(weight) > MIN_WEIGHT)
            {
               current.push_back({.offset = i * target_stride, .weight = weight});
            }
         }
         g_engine_thread_counters.morph_hook_calls.fetch_add(1, std::memory_order_relaxed);

         Pairs previous;
         bool has_previous = false;
         if (g_morph_prev_enable)
         {
            const uint32_t frame = EngineFrame::Get();
            const std::unique_lock lock(elements_mutex);
            Element& entry = elements[{weights, element, lod}];
            if (entry.frame != frame)
            {
               entry.has_previous = entry.frame != 0 && frame - entry.frame <= MAX_PREVIOUS_AGE;
               entry.previous = std::move(entry.current);
               entry.frame = frame;
            }
            // Built again in the same frame (shadows, reflections): the weights it read first stay the frame's
            else if (!entry.current.empty())
            {
               current = entry.current;
            }
            entry.current = current;
            previous = entry.previous;
            has_previous = entry.has_previous;
            if (frame - last_prune_frame > MAX_IDLE_FRAMES)
            {
               last_prune_frame = frame;
               std::erase_if(elements, [&](const auto& item)
                  {
                     const auto& [key, entry] = item;
                     return frame - entry.frame > MAX_IDLE_FRAMES; });
            }
         }

         Pairs pairs = current;
         if (has_previous)
         {
            for (const auto& [offset, weight] : previous)
            {
               if (std::ranges::none_of(current, [&](const MorphPair& pair)
                      { return pair.offset == offset; }))
               {
                  pairs.push_back({.offset = offset, .weight = 0.f});
               }
            }
            // Both halves must fit the engine's 32 registers
            if (pairs.size() > MAX_PAIRS / 2)
            {
               g_engine_thread_counters.morph_union_overflows.fetch_add(1, std::memory_order_relaxed);
               has_previous = false;
               pairs = current;
            }
         }
         if (pairs.size() % 2 != 0)
         {
            pairs.push_back({});
         }
         const uint32_t registers = uint32_t(pairs.size()) / 2;
         float* const constants = GetConstRegister(context, 15);
         for (size_t k = 0; k < pairs.size(); ++k)
         {
            constants[k * 2] = float(pairs[k].offset);
            constants[k * 2 + 1] = pairs[k].weight;
         }
         if (has_previous)
         {
            float* const previous_constants = constants + size_t(registers) * 4;
            for (size_t k = 0; k < pairs.size(); ++k)
            {
               const auto found = std::ranges::find(previous, pairs[k].offset, &MorphPair::offset);
               previous_constants[k * 2] = float(pairs[k].offset);
               previous_constants[k * 2 + 1] = (found != previous.end() ? found->weight : 0.f);
            }
            g_engine_thread_counters.morph_previous_builds.fetch_add(1, std::memory_order_relaxed);
         }
         SetVertexBuffer(context, 0, *reinterpret_cast<const uint64_t*>(entity + 0x170 + (size_t(lod) + size_t(element) * 8) * 8));
         SetIntConstant(context, 0, int(registers), has_previous ? 1 : 0, 1, 0);
      }

      void Install()
      {
         if (state != State::NotAttempted)
            return;
         auto* const base = reinterpret_cast<std::byte*>(GetModuleHandleW(ENGINE_MODULE_NAME));
         if (base == nullptr)
         {
            state = State::ModuleNotLoaded;
            return;
         }
         if (EngineFrame::game == nullptr)
         {
            state = State::NoEngineFrame;
            return;
         }
         auto created = safetyhook::InlineHook::create(g_morph_function, reinterpret_cast<void*>(&Detour));
         if (!created)
         {
            state = State::HookFailed;
            reshade::log::message(reshade::log::level::warning, "Chrome Engine Luma: couldn't hook the morph constant builder, faces get no morph motion");
            return;
         }
         hook = std::move(*created);
         state = State::Hooked;
         reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: morph constant builder hooked at engine_x64_rwdi.dll+0x{:X}", uintptr_t(g_morph_function - base)).c_str());
      }

      // Restores the original bytes while the engine module is still loaded. The map stays: a thread may still be in the detour.
      void Uninstall()
      {
         if (state != State::Hooked || GetModuleHandleW(ENGINE_MODULE_NAME) == nullptr)
            return;
         hook = {};
         state = State::NotAttempted;
      }
   } // namespace MorphHook

   // The shaders whose motion vectors a template block rewrites (MotionSpliceTable.h, from the census of each family): spliced before
   // the stock return when the game creates them. Counted since load, for the luma MCP.
   namespace MotionSplice
   {
      uint32_t patched = 0;
      uint32_t refused = 0;
   } // namespace MotionSplice

   // Includes/CameraRelative.hlsl "LumaViewModel" (b11)
   struct ViewModelConstants
   {
      std::array<std::array<float, 24>, 2> rows = {}; // Rigid view models, per table: the current world rows, then the previous ones
      std::array<uint32_t, 2> written = {};
      std::array<uint32_t, 2> frames = {};
      std::array<float, 4> previous_eye = {}; // The previous frame's camera position, w 0 if unknown
   };
   static_assert(sizeof(ViewModelConstants) == 14 * 16);
} // namespace

class ChromeEngineGame final : public Game
{
   // SMAA on the tonemap's output (linear, before the motion blur, postprocess and UI, so the UI is never antialiased) in place of the
   // game's SMAA T2x: gamma 2.2 snapshot -> predication CS on the camera pass's depth -> "DrawSMAA" -> optional RCAS, the last pass
   // writing the tonemap's target. SMAA T2x draws SMAA into the linear frame of the frame index's parity, then resolves it with the
   // previous one. Without "smaa", RCAS alone sharpens a linear copy of the target back into it. Nothing is drawn unless the bound
   // target is a single R16G16B16A16_FLOAT texture (the upgraded 1_RGBA8_SRGB_B) at the output resolution, as SMAA's metrics are the
   // swapchain's. The caller restores the state. True if SMAA ran.
   static bool RunPostTonemapAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, bool smaa)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!rtv)
         return false;
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      rtv->GetDesc(&rtv_desc);
      com_ptr<ID3D11Resource> target;
      rtv->GetResource(&target);
      uint4 target_size = {};
      DXGI_FORMAT target_format = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(target.get(), target_size, target_format);
      const uint2 size = {target_size.x, target_size.y};
      const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
      if (size != output_size || size.x == 0 || size.y == 0 || target_size.z != 1 || target_size.w != 1 || rtv_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
          rtv_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D)
         return false;

      // DrawSMAA and DrawRCAS look their passes up with ".at()": a shader reload must not release them mid-chain
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
      auto* const gamma_snapshot_ps = FindShader(device_data.native_pixel_shaders, SHADER_HASH_SMAA_GAMMA_SNAPSHOT);
      // All or nothing: no SMAA this frame while any pass is missing (async load, live reload)
      smaa = smaa && copy_vs && gamma_snapshot_ps && HasSMAAShaders(device_data);
      const bool sharpen = g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data);
      if (!smaa && !(sharpen && copy_ps))
         return false;

      if (!ViewIsOn(game_device_data.tonemap_target_srv.get(), target.get()))
      {
         game_device_data.tonemap_target_srv.reset();
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, rtv_desc.Format);
         if (FAILED(native_device->CreateShaderResourceView(target.get(), &srv_desc, &game_device_data.tonemap_target_srv)))
            return false;
      }
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      game_device_data.smaa_frame = frame_index;
      constexpr UINT bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
      // The target is read through its snapshot only: unbound, or its view would read as null
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);

      if (!smaa)
      {
         if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16B16A16_FLOAT, bind_flags, &game_device_data.rcas_input))
            return false;
         DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, copy_ps, game_device_data.tonemap_target_srv.get(), game_device_data.rcas_input.rtv.get(), size.x, size.y, false);
         DrawRCAS(native_device_context, device_data, game_device_data.rcas_input.srv.get(), rtv.get(), g_rcas_sharpness);
         return false;
      }

      if (!EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16B16A16_FLOAT, bind_flags, &game_device_data.smaa_gamma_input))
         return false;
      const bool sharpen_smaa = sharpen && EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16B16A16_FLOAT, bind_flags, &game_device_data.smaa_output);
      // Predication from the scene depth (jittered with T2x, like the color), 1:1 only at the same size. Plain ULTRA when any input is
      // missing (never scale 2 with a null texture).
      auto* const predication_cs = FindShader(device_data.native_compute_shaders, SHADER_HASH_SMAA_PREDICATION);
      const bool predicated = g_smaa_predication && predication_cs && game_device_data.depth_srv && GetViewTextureSize(game_device_data.depth_srv.get()) == size &&
                              EnsureTextureViews(native_device, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data.smaa_predication);
      // T2x with this frame's motion vectors at the target's size, else this frame is 1x
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, SHADER_HASH_SMAA_T2X_WEIGHT);
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, SHADER_HASH_SMAA_T2X_BLEND);
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, SHADER_HASH_SMAA_T2X_RESOLVE);
      bool t2x = game_device_data.t2x_active && game_device_data.motion_vectors_srv && GetViewTextureSize(game_device_data.motion_vectors_srv.get()) == size && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps;
      bool t2x_history = game_device_data.t2x_frames.HasHistory(frame_index);
      if (t2x)
      {
         t2x = game_device_data.t2x_frames.Ensure(native_device, size, &t2x_history);
      }

      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, gamma_snapshot_ps, game_device_data.tonemap_target_srv.get(), game_device_data.smaa_gamma_input.rtv.get(), size.x, size.y, false);
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      if (predicated)
      {
         ID3D11UnorderedAccessView* const predication_uav = game_device_data.smaa_predication.uav.get();
         ID3D11ShaderResourceView* const depth_srv = game_device_data.depth_srv.get();
         native_device_context->CSSetUnorderedAccessViews(0, 1, &predication_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &depth_srv);
         native_device_context->CSSetShader(predication_cs, nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         // Unbinding the mask's UAV before DrawSMAA is what makes it readable: an SRV of a resource still bound as a UAV reads as null
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
      }

      // The SMAA shaders read the target size from the Luma settings and, from the Luma data, T2x's subsample indices (the phase's, 0 for
      // 1x or an unjittered frame) and the predication scale, in both stages (the resolve too)
      const uint32_t subsample_indices = (t2x ? uint32_t(SMAAT2xFrames::SubsampleIndices(game_device_data.t2x_phase)) : 0);
      constexpr auto stages = reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel;
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, subsample_indices, 0, (predicated ? 2.f : 1.f));
      // The neighborhood blend reads the gamma snapshot too and filters it in linear light itself ("SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR")
      ID3D11ShaderResourceView* const predication_srv = (predicated ? game_device_data.smaa_predication.srv.get() : nullptr);
      ID3D11RenderTargetView* const smaa_target = (sharpen_smaa ? game_device_data.smaa_output.rtv.get() : rtv.get());
      ID3D11ShaderResourceView* const smaa_input_srv = game_device_data.smaa_gamma_input.srv.get();
      if (t2x)
      {
         const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = game_device_data.motion_vectors_srv.get()};
         DrawSMAA(native_device, native_device_context, device_data, game_device_data.t2x_frames.rtvs[frame_index & 1].get(), smaa_input_srv, smaa_input_srv, predication_srv, nullptr, &t2x_passes);
         game_device_data.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, game_device_data.motion_vectors_srv.get(), smaa_target, size, device_data.default_blend_state.get(), t2x_history, frame_index);
         g_frame_counters.t2x_resolves += (t2x_history ? 1 : 0);
         g_frame_counters.t2x_phase = uint32_t(game_device_data.t2x_phase + 1);
      }
      else
      {
         DrawSMAA(native_device, native_device_context, device_data, smaa_target, smaa_input_srv, smaa_input_srv, predication_srv);
      }
      if (sharpen_smaa)
      {
         DrawRCAS(native_device_context, device_data, game_device_data.smaa_output.srv.get(), rtv.get(), g_rcas_sharpness);
      }
      ++g_frame_counters.smaa_runs;
      g_frame_counters.smaa_predicated_runs += (predicated ? 1 : 0);

#if DEVELOPMENT
      // Calibration aid: SMAA's edges (red = horizontal, green = vertical) or the predication edge-ness (red) replace the frame
      ID3D11ShaderResourceView* const edges_srv = device_data.managed_resources.shader_resource_views["smaa_edge_detection"_h].get();
      ID3D11ShaderResourceView* const debug_srv = (g_smaa_debug_view == 1 ? edges_srv : (g_smaa_debug_view == 2 ? predication_srv : nullptr));
      if (debug_srv && copy_ps)
      {
         DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, copy_ps, debug_srv, rtv.get(), size.x, size.y, false);
      }
#endif
      return true;
   }

   // The XeGTAO passes are compiled. The caller holds "s_mutex_shader_objects".
   static bool HasXeGTAOShaders(const DeviceData& device_data)
   {
      return HasShaders(device_data.native_compute_shaders, SHADER_HASH_GTAO_PREFILTER, SHADER_HASH_GTAO_MAIN, SHADER_HASH_GTAO_DENOISE_1, SHADER_HASH_GTAO_DENOISE_2);
   }

   // XeGTAO in place of the HBAO's blur Y dispatch (immediate context), on its bindings (Luma_CE_XeGTAO.hlsl): t1 the scene depth, b0 and
   // b2 its camera constants (left bound), u0 the full-res AO target, written by the last denoise. Prefilter -> main pass (XeGTAO at
   // half resolution then upsampled, or GT-VBAO) -> AO history (SR only) -> denoise 1 (skipped after the history, GT-VBAO keeps it) ->
   // denoise 2. Returns false, before any
   // dispatch, when an input, a shader or the scratch is missing: the native blur Y then runs.
   static bool RunXeGTAO(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // Held through the dispatches so a shader reload cannot release them mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const auto& shaders = device_data.native_compute_shaders;
      if (!HasXeGTAOShaders(device_data))
         return false;

      com_ptr<ID3D11UnorderedAccessView> target_uav;
      native_device_context->CSGetUnorderedAccessViews(0, 1, &target_uav);
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      native_device_context->CSGetShaderResources(1, 1, &depth_srv);
      std::array<com_ptr<ID3D11Buffer>, 3> game_constants;
      native_device_context->CSGetConstantBuffers(0, UINT(game_constants.size()), &game_constants[0]);
      if (!target_uav || !depth_srv || !game_constants[0] || !game_constants[2])
         return false;
      D3D11_UNORDERED_ACCESS_VIEW_DESC target_desc;
      target_uav->GetDesc(&target_desc);
      const uint2 size = GetViewTextureSize(target_uav.get());
      // The shader's output type is float2 (see "XE_GTAO_FINAL_OUTPUT_TYPE")
      if (target_desc.Format != DXGI_FORMAT_R16G16_FLOAT || target_desc.ViewDimension != D3D11_UAV_DIMENSION_TEXTURE2D || size.x == 0 || size.y == 0 || GetViewTextureSize(depth_srv.get()) != size)
         return false;

      auto& scratch = game_device_data.gtao_scratch;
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
         // The half resolution main pass reads the pyramid from mip 1 and writes at its size
         const D3D11_SHADER_RESOURCE_VIEW_DESC half_srv_desc = {.Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = {.MostDetailedMip = 1, .MipLevels = desc.MipLevels - 1}};
         created = created && SUCCEEDED(native_device->CreateShaderResourceView(scratch.depth_mips.get(), &half_srv_desc, &scratch.depth_mips_half_srv));
         const uint2 half_size = {(std::max)(size.x / 2, 1u), (std::max)(size.y / 2, 1u)};
         created = created && EnsureTextureViews(native_device, half_size, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &scratch.half_working);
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
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      game_device_data.gtao_last_frame = frame_index; // In use, even if this run fails below
#if DEVELOPMENT
      scratch.output_uav = target_uav;
#endif

      // "srv" on "resource" (its texture may be typeless) at the AO's size, recreated when the resource changes
      const auto ensure_srv = [&](ID3D11Resource* resource, DXGI_FORMAT format, com_ptr<ID3D11ShaderResourceView>* srv)
      {
         if (resource == nullptr)
            return false;
         if (!ViewIsOn(srv->get(), resource))
         {
            srv->reset();
            const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, format);
            if (FAILED(native_device->CreateShaderResourceView(resource, &srv_desc, &*srv)))
               return false;
         }
         return GetViewTextureSize(srv->get()) == size;
      };
      // The G-buffer normals, else the shader derives them from depth (a null view loads 0)
      const bool has_normals = ensure_srv(game_device_data.gtao_normals.get(), DXGI_FORMAT_R10G10B10A2_UNORM, std::addressof(scratch.normals_srv));
      g_frame_counters.gtao_normals_missing += (has_normals ? 0 : 1);
      ID3D11ShaderResourceView* const normals_srv = (has_normals ? scratch.normals_srv.get() : nullptr);

      // The AO history while SR accumulates (the noise cycles only then), with this frame's motion vectors (1_RG16F_MV, drawn by the
      // camera motion pass before this dispatch, else none this frame) at the AO's size
      constexpr UINT history_bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
      const bool history_wanted = g_sr_active && g_gtao_history_weight > 0.f;
      if (!history_wanted)
      {
         scratch.history = {};
      }
      const bool temporal = history_wanted && HasShaders(shaders, SHADER_HASH_GTAO_TEMPORAL) && ensure_srv(game_device_data.motion_vectors.get(), DXGI_FORMAT_R16G16_FLOAT, std::addressof(scratch.motion_vectors_srv)) &&
                            EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16_FLOAT, history_bind_flags, &scratch.history[0]) && EnsureTextureViews(native_device, size, DXGI_FORMAT_R16G16_FLOAT, history_bind_flags, &scratch.history[1]);
      const bool history_valid = temporal && scratch.history_frame + 1 == frame_index && !device_data.force_reset_sr;
      if (temporal)
      {
         // "LumaGTAOTemporal": the shader reads only HistoryWeightRT, the camera comes from b0 and b2 (see "XE_GTAO_TEMPORAL_PREVIOUS_VIEW_Z")
         std::array<float, 20> temporal_constants = {};
         temporal_constants[18] = (history_valid ? g_gtao_history_weight : 0.f);
         if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(scratch.temporal_cb), temporal_constants.data(), sizeof(temporal_constants)))
            return false;
      }
      // GT-VBAO falls back to XeGTAO's main pass when its shader is missing; under the history, its 1 slice variant with the FAST noise
      const bool gtvbao = g_gtvbao_enable && HasShaders(shaders, SHADER_HASH_GTVBAO_MAIN);
      ID3D11ShaderResourceView* fast_noise = nullptr;
      if (const auto it = device_data.managed_resources.shader_resource_views.find("FAST Noise"_h); gtvbao && temporal && HasShaders(shaders, SHADER_HASH_GTVBAO_TEMPORAL_MAIN) && it != device_data.managed_resources.shader_resource_views.end())
      {
         fast_noise = it->second.get();
      }
      const uint32_t main_pass = (gtvbao ? (fast_noise ? SHADER_HASH_GTVBAO_TEMPORAL_MAIN : SHADER_HASH_GTVBAO_MAIN) : SHADER_HASH_GTAO_MAIN);
      // XeGTAO's main pass at half resolution, upsampled before the history and the denoise (full resolution without its shaders)
      const bool half_res = g_gtao_half_res && !gtvbao && HasShaders(shaders, SHADER_HASH_GTAO_MAIN_HALF, SHADER_HASH_GTAO_UPSAMPLE);

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // An input still bound as a graphics target (the camera motion pass's motion vectors, the G-buffer's normals) would read as null
      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], nullptr);
      bool inputs_bound_as_targets = false;
      for (const com_ptr<ID3D11RenderTargetView>& rtv : rtvs)
      {
         com_ptr<ID3D11Resource> resource;
         if (rtv)
         {
            rtv->GetResource(&resource);
         }
         inputs_bound_as_targets = inputs_bound_as_targets || (resource && (resource == game_device_data.motion_vectors || resource == game_device_data.gtao_normals));
      }
      DrawStateStack<DrawStateStackType::SimpleGraphics> graphics_state;
      if (inputs_bound_as_targets)
      {
         graphics_state.Cache(native_device_context, device_data.uav_max_count);
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      }

      // The noise pattern cycles only when SR accumulates (DLAA, FSR, XeSS, Luma TAA), otherwise it would boil
      const uint32_t noise_index = (g_sr_active ? (frame_index % 64) : 0);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, noise_index, uint32_t(g_gtao_debug_view), (gtvbao ? g_gtvbao_final_value_power : g_gtao_final_value_power), g_gtao_radius_override);
      ID3D11SamplerState* const point_sampler = device_data.sampler_state_point.get();
      native_device_context->CSSetSamplers(0, 1, &point_sampler);

      // Each pass binds its destination UAVs before its source SRVs: D3D11 otherwise nulls an SRV that still aliases the previous pass's
      // bound UAV (u0, the game's target, is unbound after the last pass; the restore below binds it back as the game had it)
      ID3D11ShaderResourceView* const null_srvs[5] = {};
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
      pass(SHADER_HASH_GTAO_PREFILTER, {mip_uavs[0].get(), mip_uavs[1].get(), mip_uavs[2].get(), mip_uavs[3].get(), mip_uavs[4].get()}, {depth_srv.get()}, (size.x + 15) / 16, (size.y + 15) / 16);
      if (half_res)
      {
         const uint2 half_size = GetViewTextureSize(scratch.half_working.uav.get());
         pass(SHADER_HASH_GTAO_MAIN_HALF, {scratch.half_working.uav.get()}, {scratch.depth_mips_half_srv.get(), normals_srv, scratch.depth_mips_srv.get()}, (half_size.x + 7) / 8, (half_size.y + 7) / 8);
         pass(SHADER_HASH_GTAO_UPSAMPLE, {scratch.working[0].uav.get()}, {scratch.half_working.srv.get(), nullptr, scratch.depth_mips_srv.get()}, (size.x + 7) / 8, (size.y + 7) / 8);
         ++g_frame_counters.gtao_half_res_runs;
      }
      else
      {
         pass(main_pass, {scratch.working[0].uav.get()}, {scratch.depth_mips_srv.get(), normals_srv, nullptr, nullptr, fast_noise}, (size.x + 7) / 8, (size.y + 7) / 8);
      }
      UINT denoise_source = 0;
      if (temporal)
      {
         ID3D11Buffer* const temporal_cb = scratch.temporal_cb.get();
         native_device_context->CSSetConstantBuffers(GTAO_TEMPORAL_CBUFFER_SLOT, 1, &temporal_cb);
         const uint32_t previous = scratch.history_index, next = previous ^ 1u;
         pass(SHADER_HASH_GTAO_TEMPORAL, {scratch.working[1].uav.get(), scratch.history[next].uav.get()}, {scratch.working[0].srv.get(), scratch.history[previous].srv.get(), scratch.motion_vectors_srv.get(), depth_srv.get()}, (size.x + 7) / 8, (size.y + 7) / 8);
         scratch.history_index = next;
         scratch.history_frame = frame_index;
         g_frame_counters.gtao_history_used += (history_valid ? 1 : 0);
         denoise_source = 1;
      }
      // One denoise after the history (Intel's XeGTAO.h with TAA); GT-VBAO keeps both, its bitmask noise is coarser
      if (!temporal || gtvbao)
      {
         pass(SHADER_HASH_GTAO_DENOISE_1, {scratch.working[denoise_source ^ 1].uav.get()}, {scratch.working[denoise_source].srv.get()}, (size.x + 15) / 16, (size.y + 7) / 8);
         denoise_source ^= 1;
      }
      pass(SHADER_HASH_GTAO_DENOISE_2, {target_uav.get()}, {scratch.working[denoise_source].srv.get()}, (size.x + 15) / 16, (size.y + 7) / 8);
#if DEVELOPMENT
      QueueInjectedPassTrace(native_device_context, (gtvbao ? "Luma GT-VBAO" : "Luma XeGTAO"), target_uav.get());
#endif
      if (inputs_bound_as_targets)
      {
         graphics_state.Restore(native_device_context);
      }
      compute_state.Restore(native_device_context);
      ++g_frame_counters.gtao_runs;
      return true;
   }

public:
   std::unique_ptr<std::byte[]> PatchShaderBytecodeSync(const std::byte* code, size_t& size, reshade::api::pipeline_subobject_type type, uint64_t shader_hash, const std::byte* shader_object, size_t shader_object_size) override
   {
      if (type != reshade::api::pipeline_subobject_type::vertex_shader && type != reshade::api::pipeline_subobject_type::pixel_shader)
         return nullptr;
      // "SHADER_HASHES_SCALAR_SPECULAR": "mul_sat r.c, a, b" -> "mul r.c, a, b", "max r.c, r.c, l(0)", "min r.c, r.c, l(SCENE_SPECULAR_MAX)"
      const auto unclamp_scalar_specular = [&]() -> std::unique_ptr<std::byte[]>
      {
         std::vector<uint32_t> tokens;
         std::vector<DXBC::Instruction> instructions;
         size_t first_body = 0;
         if (!DXBC::ReadPatchProgram(code, size, &tokens, &instructions, &first_body))
            return nullptr;
         const auto last_mul_sat = std::find_if(instructions.rbegin(), instructions.rend(), [&](const DXBC::Instruction& instruction)
            { return instruction.opcode == D3D10_SB_OPCODE_MUL && DECODE_IS_D3D10_SB_INSTRUCTION_SATURATE_ENABLED(tokens[instruction.begin]); });
         if (last_mul_sat == instructions.rend() || last_mul_sat->length != 7)
            return nullptr;
         const size_t begin = last_mul_sat->begin;
         const uint32_t destination = tokens[begin + 1];
         const uint32_t mask = DECODE_D3D10_SB_OPERAND_4_COMPONENT_MASK(destination) >> D3D10_SB_OPERAND_4_COMPONENT_MASK_SHIFT;
         if (DECODE_D3D10_SB_OPERAND_TYPE(destination) != D3D10_SB_OPERAND_TYPE_TEMP || DECODE_IS_D3D10_SB_OPERAND_EXTENDED(destination) || std::popcount(mask) != 1)
            return nullptr;
         const uint32_t temp = tokens[begin + 2];
         const uint32_t component = uint32_t(std::countr_zero(mask));
         const uint32_t source = DXBC::Source(D3D10_SB_OPERAND_TYPE_TEMP, component, component, component, component);
         const uint32_t scalar = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_1_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32);
         tokens[begin] &= ~D3D10_SB_INSTRUCTION_SATURATE_MASK;
         const uint32_t clamp[] = {
            DXBC::Opcode(D3D10_SB_OPCODE_MAX, 7), destination, temp, source, temp, scalar, std::bit_cast<uint32_t>(0.f),
            DXBC::Opcode(D3D10_SB_OPCODE_MIN, 7), destination, temp, source, temp, scalar, std::bit_cast<uint32_t>(SCENE_SPECULAR_MAX)};
         tokens.insert(tokens.begin() + begin + last_mul_sat->length, std::begin(clamp), std::end(clamp));
         return DXBC::FinishPatchProgram(tokens, &size);
      };
      std::unique_ptr<std::byte[]> unclamped;
      if (type == reshade::api::pipeline_subobject_type::pixel_shader && std::ranges::contains(SHADER_HASHES_SCALAR_SPECULAR, uint32_t(shader_hash)) && GetShaderDefineCompiledNumericalValue(char_ptr_crc32("TONEMAP_TYPE")) >= 1)
      {
         unclamped = unclamp_scalar_specular();
         if (unclamped)
         {
            code = unclamped.get();
         }
         else
         {
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: {:#010X} specular left clamped", uint32_t(shader_hash)).c_str());
         }
      }
      if (g_engine_build == nullptr)
         return unclamped;
      const std::span<const MotionSpliceShader> splice_shaders = g_engine_build->motion_splice_shaders;
      const auto entry = std::ranges::lower_bound(splice_shaders, uint32_t(shader_hash), {}, &MotionSpliceShader::hash);
      if (entry == splice_shaders.end() || entry->hash != uint32_t(shader_hash))
         return unclamped;
      std::string error;
      std::unique_ptr<std::byte[]> patched = DXBC::SpliceBeforeReturn(code, &size, shader_object, shader_object_size, g_engine_build->motion_splice_templates[entry->template_index],
         std::span(entry->outputs).first(entry->output_count), std::span(entry->output_reads).first(entry->output_read_count), &error,
         entry->added_output_count);
      if (patched)
      {
         std::atomic_ref(MotionSplice::patched).fetch_add(1, std::memory_order_relaxed);
      }
      else
      {
         std::atomic_ref(MotionSplice::refused).fetch_add(1, std::memory_order_relaxed);
         reshade::log::message(reshade::log::level::warning,
            std::format("Chrome Engine Luma: {} {:#010X} left unpatched: {}", MOTION_SPLICE_FAMILY_TAGS[size_t(entry->family)], uint32_t(shader_hash), error).c_str());
         return unclamped;
      }
      return patched;
   }

   void OnInit(bool async) override
   {
#if DEVELOPMENT
      Mcp::RegisterValues({{"exposure", &cb_luma_global_settings.GameSettings.Exposure, 0.f, 2.f},
         {"contrast", &cb_luma_global_settings.GameSettings.Contrast, 0.f, 2.f},
         {"saturation", &cb_luma_global_settings.GameSettings.Saturation, 0.f, 2.f},
         {"highlights_desaturation", &cb_luma_global_settings.GameSettings.HighlightsDesaturation, 0.f, 1.f},
         {"dithering", &cb_luma_global_settings.GameSettings.Dithering, 0.f, 1.f},
         {"video_autohdr_enable", &cb_luma_global_settings.GameSettings.VideoAutoHDREnable, 0.f, 1.f},
         {"video_autohdr_boost", &cb_luma_global_settings.GameSettings.VideoAutoHDRBoost, 0.f, 1.f},
         {"film_grain_intensity", &cb_luma_global_settings.GameSettings.FilmGrainIntensity, 0.f, 1.f},
         {"chromatic_aberration_intensity", &cb_luma_global_settings.GameSettings.ChromaticAberrationIntensity, 0.f, 2.f},
         {"bloom_intensity", &cb_luma_global_settings.GameSettings.BloomIntensity, 0.f, 2.f},
         {"sun_flare_intensity", &cb_luma_global_settings.GameSettings.SunFlareIntensity, 0.f, 2.f},
         {"lens_flare_intensity", &cb_luma_global_settings.GameSettings.LensFlareIntensity, 0.f, 2.f},
         {"auto_exposure_clamp", &cb_luma_global_settings.GameSettings.AutoExposureClamp, 0.f, 1.f},
         {"improved_sun", &cb_luma_global_settings.GameSettings.ImprovedSun, 0.f, 1.f},
         {"boost_sky", &cb_luma_global_settings.GameSettings.BoostSky, 0.f, 1.f},
         {"color_grading_intensity", &cb_luma_global_settings.GameSettings.ColorGradingIntensity, 0.f, 1.f}});
      Mcp::RegisterCounters({{"ce.tonemap_draws", &g_last_frame_counters.tonemap_draws},
         {"ce.post_process_draws", &g_last_frame_counters.post_process_draws},
         {"ce.curves_dequantizations", &g_last_frame_counters.curves_dequantizations},
         {"ce.final_copies", &g_last_frame_counters.final_copies},
         {"ce.final_copies_windowed", &g_last_frame_counters.final_copies_windowed},
         {"ce.final_copy_fp16_sources", &g_last_frame_counters.final_copy_fp16_sources},
         {"ce.bink_draws", &g_last_frame_counters.bink_draws},
         {"ce.bink_back_buffer_draws", &g_last_frame_counters.bink_back_buffer_draws},
         {"ce.bink1_draws", &g_last_frame_counters.bink1_draws},
         {"ce.bink_hook_state", &BinkHook::state.value},
         {"ce.engine_build", &g_engine_build_number},
         {"ce.hidden_ui_draws", &g_last_frame_counters.hidden_ui_draws},
         {"ce.back_buffer_rect_scales", &g_last_frame_counters.back_buffer_rect_scales},
         {"ce.depth_pass_unbound", &g_last_frame_counters.depth_pass_unbound},
         {"ce.depth_pass_draws", &g_last_frame_counters.depth_pass_draws},
         {"ce.depth_pass_unsupported", &g_last_frame_counters.depth_pass_unsupported},
         {"ce.frames_without_post_process", &g_frames_without_post_process},
         {"ce.frames_without_final_copy", &g_frames_without_final_copy},
         {"ce.mirrored_resources", &g_mirrored_resources},
         {"ce.gamma_patch_state", &GammaRampPatch::state.value},
         {"ce.resolution_patch_state", &ResolutionPatch::state.value},
         {"ce.resolution_reader_calls", &ResolutionPatch::reader_calls},
         {"ce.resolution_window_resizes", &ResolutionPatch::window_resizes},
         {"ce.resolution_swapchain_resizes", &ResolutionPatch::swapchain_resizes},
         {"ce.resolution_menu_changes", &ResolutionPatch::menu_resolution_changes},
         {"ce.render_width", &ResolutionPatch::sizes.render_width},
         {"ce.render_height", &ResolutionPatch::sizes.render_height},
         {"ce.output_width", &ResolutionPatch::sizes.output_width},
         {"ce.output_height", &ResolutionPatch::sizes.output_height},
         {"ce.sr_draws", &g_last_frame_counters.sr_draws},
         {"ce.sr_before_post_draws", &g_last_frame_counters.sr_before_post_draws},
         {"ce.scene_twin_draws", &g_last_frame_counters.scene_twin_draws},
         {"ce.scene_twin_refreshes", &g_last_frame_counters.scene_twin_refreshes},
         {"ce.scene_twin_depth_tested", &g_last_frame_counters.scene_twin_depth_tested},
         {"ce.scene_twin_copies_back", &g_last_frame_counters.scene_twin_copies_back},
         {"ce.scene_twin_nvdof_waits", &g_last_frame_counters.scene_twin_nvdof_waits},
         {"ce.scene_mip_bias_switches", &g_last_frame_counters.scene_mip_bias_switches},
         {"ce.nvidia_shadow_shifts", &g_last_frame_counters.nvidia_shadow_shifts},
         {"ce.scene_twins", &g_last_frame_counters.scene_twins},
         {"ce.camera_pass_draws", &g_last_frame_counters.camera_pass_draws},
         {"ce.camera_pass_previous_eyes", &g_last_frame_counters.camera_pass_previous_eyes},
         {"ce.smaa_skipped_draws", &g_last_frame_counters.smaa_skipped_draws},
         {"ce.poster_rt3_unbinds", &g_last_frame_counters.poster_rt3_unbinds},
         {"ce.jitter_table_state", &JitterTable::state.value},
         {"ce.aa_force_state", &MenuOptionAA::state.value},
         {"ce.aa_original_value", &MenuOptionAA::original_value},
         {"ce.motion_blur_hook_state", &EnableMotionBlurHook::state.value},
         {"ce.motion_blur_disable_requests", &EnableMotionBlurHook::disable_requests},
         {"ce.viewmodel_replaced_draws", &g_last_frame_counters.viewmodel_replaced_draws},
         {"ce.viewmodel_unreplaced_draws", &g_last_frame_counters.viewmodel_unreplaced_draws},
         { "ce.camera_cb_misses",
            &g_last_frame_counters.camera_cb_misses }});
      Mcp::RegisterShaderTags("post_process", SHADER_HASHES_POST_PROCESS);
      Mcp::RegisterShaderTags("final_copy", std::array<uint32_t, 2>{SHADER_HASH_COPY, SHADER_HASH_COPY_GAMMA_WINDOWED});
      Mcp::RegisterShaderTags("tonemap", std::array<uint32_t, 1>{SHADER_HASH_TONEMAP});
      Mcp::RegisterShaderTags("video", SHADER_HASHES_BINK);
      Mcp::RegisterShaderTags("smaa", std::array<uint32_t, 4>{SHADER_HASH_SMAA_EDGE_DETECTION, SHADER_HASH_SMAA_BLEND_WEIGHT, SHADER_HASH_SMAA_NEIGHBORHOOD_BLEND, SHADER_HASH_SMAA_RESOLVE});
      Mcp::RegisterShaderTags("camera_mv", std::array<uint32_t, 1>{SHADER_HASH_CAMERA_MOTION_VECTORS});
      Mcp::RegisterShaderTags("poster_decal", std::array<uint32_t, 1>{SHADER_HASH_POSTER_DECAL});
      Mcp::RegisterShaderTags("reactive", SHADER_HASHES_REACTIVE);
      // File replacements carrying the glow, flare, exposure and sky settings: glow_extract (DI/DIR, DL), sun_flares,
      // glow_lens_flares_0..7, glow_lens_flares_add, avg, DL's sky_clouds
      Mcp::RegisterShaderTags("glow", std::array<uint32_t, 5>{0x852EAC13, 0x9648C271, 0x3F53E66E, 0x57F9AF2E, 0x7B8A6DC4});
      Mcp::RegisterShaderTags("exposure_average", std::array<uint32_t, 1>{SHADER_HASH_EXPOSURE_AVERAGE});
      Mcp::RegisterShaderTags("sky", std::array<uint32_t, 1>{0x975AA892});
      // 2: the reactive mask, 3: the transparency & composition mask (red)
      Mcp::RegisterInts({{"mv_debug_view", &g_mv_debug_view, MV_DEBUG_VIEW_OFF, MV_DEBUG_VIEW_FIRST_MASK + 1}});
      Mcp::RegisterCounters({{"ce.reactive_draws", &g_last_frame_counters.reactive_draws}, { "ce.camera_motion_draws",
                                &g_last_frame_counters.camera_motion_draws }});
      Mcp::RegisterShaderTags("scene_post_first", SHADER_HASHES_SCENE_POST_FIRST);
      Mcp::RegisterToggles({{"sr_before_post", &g_sr_before_post}, { "morph_prev_enable",
                               &g_morph_prev_enable }});
      Mcp::RegisterToggles({{"nvidia_shadow_jitter_fix", &g_nvidia_shadow_jitter_fix}, { "curves_dequantize",
                               &g_curves_dequantize }});
      Mcp::RegisterCounters({{"ce.morph_hook_state", &MorphHook::state.value}, {"ce.morph_hook_calls", &g_last_frame_counters.morph_hook_calls}, {"ce.morph_previous_builds", &g_last_frame_counters.morph_previous_builds},
         { "ce.morph_union_overflows",
            &g_last_frame_counters.morph_union_overflows }});
      Mcp::RegisterToggles({{ "sr_reactive_enable",
         &g_sr_reactive_enable }});
      Mcp::RegisterValues({{"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}, {"sr_reactive_water", &g_sr_opaque_water_reactivity, 0.f, 1.f}});
      Mcp::RegisterCounters({{"ce.rigid_vm_hook_state", &RigidViewModelHook::state.value},
         {"ce.rigid_vm_hook_calls", &g_last_frame_counters.rigid_vm_hook_calls},
         {"ce.rigid_vm_slots_written", &g_last_frame_counters.rigid_vm_slots_written},
         {"ce.rigid_vm_draws", &g_last_frame_counters.rigid_vm_draws},
         {"ce.rigid_vm_matched", &g_last_frame_counters.rigid_vm_matched},
         { "ce.rigid_vm_prev_differs",
            &g_last_frame_counters.rigid_vm_prev_differs }});
      Mcp::RegisterToggles({{ "rigid_vm_prev_enable",
         &g_rigid_vm_prev_enable }});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("sr.exposure", sr_exposure.texture), MCP_GAME_TEXTURE("sr.reactive", reactive_mask.texture), MCP_GAME_TEXTURE("sr.transparency", transparency_mask.texture),
         MCP_GAME_TEXTURE("sr.draws_mask", draws_mask.texture), MCP_GAME_TEXTURE("ce.scene_twin", scene_twin), MCP_GAME_TEXTURE("ce.dequantized_curves", dequantized_curves.texture)});
      Mcp::RegisterInts({{"bone_history_max_gap", &g_bone_history_max_gap, 1, 64}});
      Mcp::RegisterCounters({{"ce.bone_history_state", &BoneHistoryPatch::state.value}, {"ce.bone_history_commits", &g_last_frame_counters.bone_history_commits},
         {"ce.bone_history_repeat_commits", &g_last_frame_counters.bone_history_repeat_commits}, { "ce.bone_history_gap_commits",
            &g_last_frame_counters.bone_history_gap_commits }});
      // The shaders spliced in at creation (MotionSpliceTable.h), tagged by family, and the replaced wind VS, of every engine build (the
      // build isn't known before the device)
      {
         std::array<std::vector<uint32_t>, MOTION_SPLICE_FAMILY_TAGS.size()> family_hashes;
         std::vector<uint32_t> wind_hashes;
         for (const EngineBuild* const build : ENGINE_BUILDS)
         {
            for (const MotionSpliceShader& shader : build->motion_splice_shaders)
            {
               family_hashes[size_t(shader.family)].push_back(shader.hash);
            }
            wind_hashes.append_range(build->rigid_world_wind_vs);
         }
         for (size_t family = 0; family < family_hashes.size(); family++)
         {
            Mcp::RegisterShaderTags(MOTION_SPLICE_FAMILY_TAGS[family], family_hashes[family]);
         }
         Mcp::RegisterShaderTags("rigid_world_wind_vs", wind_hashes);
      }
      Mcp::RegisterCounters({{"ce.splice_patched", &MotionSplice::patched}, { "ce.splice_refused",
                                &MotionSplice::refused }});
      Mcp::RegisterToggles({{ "rigid_world_prev_enable",
         &g_rigid_world_prev_enable }});
      Mcp::RegisterShaderTags("fan_vs", std::array<uint32_t, 1>{SHADER_HASH_FAN_VS});
      Mcp::RegisterShaderTags("highlight_vs", std::array<uint32_t, 1>{SHADER_HASH_HIGHLIGHT_VS});
      Mcp::RegisterCounters({{"ce.highlight_draws", &g_last_frame_counters.highlight_draws}, { "ce.highlight_relative_draws",
                                &g_last_frame_counters.highlight_relative_draws }});
      Mcp::RegisterCounters({{"ce.fan_draws", &g_last_frame_counters.fan_draws}, {"ce.fan_previous_draws", &g_last_frame_counters.fan_previous_draws}, { "ce.fan_unkeyed_draws",
                                &g_last_frame_counters.fan_unkeyed_draws }});
      Mcp::RegisterCounters({{"ce.rigid_world_draws", &g_last_frame_counters.rigid_world_draws}, {"ce.rigid_world_moving_draws", &g_last_frame_counters.rigid_world_moving_draws},
         { "ce.rigid_world_moving_instances",
            &g_last_frame_counters.rigid_world_moving_instances }});
      Mcp::RegisterToggles({{"hide_ui", &g_hide_ui}, {"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, { "smaa_predication",
                               &g_smaa_predication }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}});
      Mcp::RegisterInts({{"smaa_debug_view", &g_smaa_debug_view, 0, 2}});
      Mcp::RegisterCounters({{"ce.smaa_runs", &g_last_frame_counters.smaa_runs}, {"ce.smaa_predicated_runs", &g_last_frame_counters.smaa_predicated_runs},
         {"ce.t2x_resolves", &g_last_frame_counters.t2x_resolves}, { "ce.t2x_phase",
            &g_last_frame_counters.t2x_phase }});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.gamma_input", smaa_gamma_input.texture), MCP_GAME_TEXTURE("smaa.pred_mask", smaa_predication.texture),
         MCP_GAME_TEXTURE("smaa.output", smaa_output.texture), MCP_GAME_TEXTURE("smaa.rcas_input", rcas_input.texture), MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames.textures[0]),
         MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames.textures[1]), MCP_GAME_TEXTURE("ce.depth_pass_target", depth_pass_target.texture)});
      Mcp::RegisterToggles({{"gtao_enable", &g_gtao_enable}, { "gtvbao_enable",
                               &g_gtvbao_enable }});
      Mcp::RegisterToggles({{ "gtao_half_res",
         &g_gtao_half_res }});
      Mcp::RegisterValues({{"gtao_final_value_power", &g_gtao_final_value_power, 0.3f, 4.5f}, {"gtvbao_final_value_power", &g_gtvbao_final_value_power, 0.2f, 4.5f},
         {"gtao_history_weight", &g_gtao_history_weight, 0.f, 0.98f}, {"gtao_radius_override", &g_gtao_radius_override, 0.f, 5.f}});
      Mcp::RegisterInts({{"gtao_debug_view", &g_gtao_debug_view, 0, 4}});
      Mcp::RegisterCounters({{"ce.gtao_runs", &g_last_frame_counters.gtao_runs}, {"ce.gtao_history_used", &g_last_frame_counters.gtao_history_used},
         {"ce.gtao_native_skips", &g_last_frame_counters.gtao_native_skips}, { "ce.gtao_normals_missing",
            &g_last_frame_counters.gtao_normals_missing }});
      Mcp::RegisterCounters({{ "ce.gtao_half_res_runs",
         &g_last_frame_counters.gtao_half_res_runs }});
      // "gtao.output" is the game's AO target (blur Y's u0), which XeGTAO's last denoiser writes
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("gtao.depth_mips", gtao_scratch.depth_mips), MCP_GAME_TEXTURE("gtao.half_working", gtao_scratch.half_working.texture), MCP_GAME_TEXTURE("gtao.working_0", gtao_scratch.working[0].texture),
         MCP_GAME_TEXTURE("gtao.working_1", gtao_scratch.working[1].texture), MCP_GAME_TEXTURE("gtao.history_0", gtao_scratch.history[0].texture),
         MCP_GAME_TEXTURE("gtao.history_1", gtao_scratch.history[1].texture), MCP_GAME_TEXTURE("gtao.output", gtao_scratch.output_uav)});
#endif
      native_shaders_definitions.emplace(SHADER_HASH_SR_EXPOSURE, ShaderDefinition{.file_name = "Luma_CE_SRInputs", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "exposure_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_REACTIVE_MASKS, ShaderDefinition{.file_name = "Luma_CE_SRInputs", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "masks_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_SMAA_PREDICATION, ShaderDefinition{.file_name = "Luma_CE_SMAA", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "predication_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_SMAA_GAMMA_SNAPSHOT, ShaderDefinition{.file_name = "Luma_CE_SMAA", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "gamma_snapshot_ps"});
      native_shaders_definitions.emplace(SHADER_HASH_SMAA_T2X_WEIGHT,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(SHADER_HASH_SMAA_T2X_BLEND,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(SHADER_HASH_SMAA_T2X_RESOLVE,
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(SHADER_HASH_REACTIVE_CONSTANT, ShaderDefinition{.file_name = "Luma_CE_SRInputs", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "reactive_constant_ps"});
      native_shaders_definitions.emplace(SHADER_HASH_CURVES_DEQUANTIZE, ShaderDefinition{.file_name = "Luma_CE_Curves", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "dequantize_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_SCENE_WRITE_BACK, ShaderDefinition{.file_name = "Luma_CE_SRInputs", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "scene_write_back_ps"});
      native_shaders_definitions.emplace(SHADER_HASH_GTAO_PREFILTER, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "prefilter_depths16x16_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_GTAO_MAIN, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "main_pass_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_GTAO_DENOISE_1, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "denoise_pass_cs", .defines_data = {{"XE_GTAO_FINAL_APPLY", "0"}}});
      native_shaders_definitions.emplace(SHADER_HASH_GTAO_DENOISE_2, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "denoise_pass_cs", .defines_data = {{"XE_GTAO_FINAL_APPLY", "1"}}});
      native_shaders_definitions.emplace(SHADER_HASH_GTVBAO_MAIN, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "gtvbao_main_pass_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_GTVBAO_TEMPORAL_MAIN,
         ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "gtvbao_main_pass_cs", .defines_data = {{"GTVBAO_SLICE_COUNT", "1.0"}, {"GTVBAO_FAST_NOISE", "1"}}});
      native_shaders_definitions.emplace(SHADER_HASH_GTAO_TEMPORAL, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "temporal_pass_cs"});
      native_shaders_definitions.emplace(SHADER_HASH_GTAO_MAIN_HALF, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "main_pass_cs", .defines_data = {{"CE_GTAO_HALF_RES", "1"}}});
      native_shaders_definitions.emplace(SHADER_HASH_GTAO_UPSAMPLE, ShaderDefinition{.file_name = "Luma_CE_XeGTAO", .type = reshade::api::pipeline_subobject_type::compute_shader, .function_name = "upsample_pass_cs"});
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", '1', true, false, "0 - Vanilla SDR\n1 - Luma HDR (Vanilla+)", 1},
         {"XE_GTAO_QUALITY", '3', true, false, "XeGTAO quality (slice count)\n0 - Low\n1 - Medium\n2 - High\n3 - Very High\n4 - Ultra", 4},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      // Linear post processing: every post target is written and read through sRGB views (render loop "f:srgb" RTVs), so the shaders see
      // linear values, 1 = SDR white, and the swapchain is R8G8B8A8_UNORM_SRGB. Graded on sRGB, emulated as gamma 2.2.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      // The HUD, menus and text draw onto the back buffer after the final copy (scene + world item highlights, display mapped): the final
      // copy and the back buffer video pre-scale by Game / UI Paper White, the composition scales the whole canvas by UI Paper White
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // Game shaders bind b0, b2, b3 and b4 only (census of both shader caches)
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;

      default_luma_global_game_settings.Exposure = cb_luma_global_settings.GameSettings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = cb_luma_global_settings.GameSettings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = cb_luma_global_settings.GameSettings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = cb_luma_global_settings.GameSettings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.Dithering = cb_luma_global_settings.GameSettings.Dithering = 1.f;
      default_luma_global_game_settings.VideoAutoHDREnable = cb_luma_global_settings.GameSettings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = cb_luma_global_settings.GameSettings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.FilmGrainIntensity = cb_luma_global_settings.GameSettings.FilmGrainIntensity = 1.f;
      default_luma_global_game_settings.ChromaticAberrationIntensity = cb_luma_global_settings.GameSettings.ChromaticAberrationIntensity = 1.f;
      default_luma_global_game_settings.BloomIntensity = cb_luma_global_settings.GameSettings.BloomIntensity = 1.f;
      default_luma_global_game_settings.SunFlareIntensity = cb_luma_global_settings.GameSettings.SunFlareIntensity = 1.f;
      default_luma_global_game_settings.LensFlareIntensity = cb_luma_global_settings.GameSettings.LensFlareIntensity = 1.f;
      // On: Luma's HDR lighting is what makes small highlights darken the auto exposure
      default_luma_global_game_settings.AutoExposureClamp = cb_luma_global_settings.GameSettings.AutoExposureClamp = 1.f;
      // On: a fix (the vanilla disc sits off its star and flares); Boost Sky is a look change, off
      default_luma_global_game_settings.ImprovedSun = cb_luma_global_settings.GameSettings.ImprovedSun = 1.f;
      default_luma_global_game_settings.BoostSky = cb_luma_global_settings.GameSettings.BoostSky = 0.f;
      default_luma_global_game_settings.ColorGradingIntensity = cb_luma_global_settings.GameSettings.ColorGradingIntensity = 1.f;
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
      auto& game_settings = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", game_settings.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", game_settings.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", game_settings.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", game_settings.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "Dithering", game_settings.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", game_settings.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", game_settings.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "FilmGrainIntensity", game_settings.FilmGrainIntensity);
      reshade::get_config_value(nullptr, NAME, "ChromaticAberrationIntensity", game_settings.ChromaticAberrationIntensity);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", game_settings.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "SunFlareIntensity", game_settings.SunFlareIntensity);
      reshade::get_config_value(nullptr, NAME, "LensFlareIntensity", game_settings.LensFlareIntensity);
      reshade::get_config_value(nullptr, NAME, "AutoExposureClamp", game_settings.AutoExposureClamp);
      reshade::get_config_value(nullptr, NAME, "ImprovedSun", game_settings.ImprovedSun);
      reshade::get_config_value(nullptr, NAME, "BoostSky", game_settings.BoostSky);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", game_settings.ColorGradingIntensity);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& game_settings = cb_luma_global_settings.GameSettings;

      ImGui::SeparatorText("Anti-Aliasing");
#if DEVELOPMENT
      ImGui::BeginDisabled(!g_sr_active);
      DrawRenderScaleSlider(&g_render_scale, MIN_RENDER_SCALE, "The resolution the game renders at, upscaled by DLSS/FSR/XeSS or Luma TAA.\nApplies at the next game start, in Borderless or Windowed.");
      ImGui::EndDisabled();
      if (const std::optional<ResolutionPatch::SizeMap> map = ResolutionPatch::GetSizeMap())
      {
         ImGui::Text("Rendering %ux%u, upscaled to %ux%u", map->render_width, map->render_height, map->output_width, map->output_height);
      }
      else if (ResolutionPatch::state == ResolutionPatch::State::ExclusiveFullscreen)
      {
         ImGui::TextUnformatted("Full resolution (exclusive fullscreen)");
      }
#endif
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Replaces the game's SMAA with Luma's (works with the game's Anti-Aliasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).", g_sr_active);
      ImGui::BeginDisabled(!g_smaa_enable || g_sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.", g_sr_active);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable && !g_sr_active);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      ImGui::EndDisabled();
#if DEVELOPMENT
      DrawSettingCheckbox("SMAA Predication", "SMAAPredication", &g_smaa_predication, true, nullptr);
      ImGui::Combo("SMAA Debug View", &g_smaa_debug_view, "Off\0Edges\0Predication\0");
#endif

      ImGui::SeparatorText("Grade");

      DrawSettingSlider("Exposure", "Exposure", &game_settings.Exposure, default_luma_global_game_settings.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");

      DrawSettingSlider("Contrast", "Contrast", &game_settings.Contrast, default_luma_global_game_settings.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");

      DrawSettingSlider("Saturation", "Saturation", &game_settings.Saturation, default_luma_global_game_settings.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");

      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &game_settings.HighlightsDesaturation, default_luma_global_game_settings.HighlightsDesaturation, 0.f, 1.f, "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");

      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &game_settings.ColorGradingIntensity, default_luma_global_game_settings.ColorGradingIntensity, 0.f, 1.f, "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      DrawSettingCheckbox("Auto Exposure Clamp", "AutoExposureClamp", &game_settings.AutoExposureClamp, default_luma_global_game_settings.AutoExposureClamp, "Keeps small, very bright highlights from darkening the whole picture, HDR only.");

      ImGui::SeparatorText("Bloom");

      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &game_settings.BloomIntensity, default_luma_global_game_settings.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

      ImGui::SeparatorText("Ambient Occlusion");
      DrawSettingCheckbox("XeGTAO Enable", "XeGTAOEnable", &g_gtao_enable, true, "Replaces the game's HBAO with XeGTAO (cleaner, more accurate ambient occlusion; requires Ambient Occlusion on and, in Dying Light, NVIDIA HBAO+ off in the game's settings).");
      DrawSettingCheckbox("GT-VBAO Enable", "GTVBAOEnable", &g_gtvbao_enable, false, "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.", !g_gtao_enable, false);
#if DEVELOPMENT || TEST
      ImGui::BeginDisabled(!g_gtao_enable);
      ImGui::SliderFloat("GTAO Final Value Power", &g_gtao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Midtone darkness of the occlusion (2.2 = Intel default). Not saved.");
      }
      ImGui::SliderFloat("GT-VBAO Final Value Power", &g_gtvbao_final_value_power, 0.2f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("GT-VBAO's darkness dial, in place of the one above while GT-VBAO Enable is on. Not saved.");
      }
      ImGui::SliderFloat("GTAO Radius Override", &g_gtao_radius_override, 0.f, 5.f, "%.3f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Radius in metres, capped to a tenth of the screen height (0 = the shader's EFFECT_RADIUS). Not saved.");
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
         ImGui::SetTooltip("Written to the game's AO target, so it shows through the lighting. Not saved.");
      }
#endif
      ImGui::EndDisabled();
#endif

      ImGui::SeparatorText("Effects");

      // Both act only while the matching game option is on (postprocess noise variants, aberration enable in its cbuffer)
      DrawSettingSlider("Film Grain Intensity", "FilmGrainIntensity", &game_settings.FilmGrainIntensity, default_luma_global_game_settings.FilmGrainIntensity, 0.f, 1.f, "Scales the game's film grain (1 = vanilla, 0 = off).");

      DrawSettingSlider("Chromatic Aberration Intensity", "ChromaticAberrationIntensity", &game_settings.ChromaticAberrationIntensity, default_luma_global_game_settings.ChromaticAberrationIntensity, 0.f, 2.f, "Scales the game's color fringing toward the screen edges (1 = vanilla, 0 = none).");

      DrawSettingSlider("Lens Flare Intensity", "LensFlareIntensity", &game_settings.LensFlareIntensity, default_luma_global_game_settings.LensFlareIntensity, 0.f, 2.f, "Lens-flare / glare strength (1 = vanilla, 0 = off).");

      // Acts only while the game's Sun Flare option is on
      DrawSettingSlider("Sun Flare Intensity", "SunFlareIntensity", &game_settings.SunFlareIntensity, default_luma_global_game_settings.SunFlareIntensity, 0.f, 2.f, "Strength of the flares around the sun (1 = vanilla, 0 = off).");

      if (g_dying_light)
      {
         DrawSettingCheckbox("Improved Sun", "ImprovedSun", &game_settings.ImprovedSun, default_luma_global_game_settings.ImprovedSun, "A larger, brighter sun with a soft edge, centered on its glare and flares.");
         DrawSettingCheckbox("Boost Sky", "BoostSky", &game_settings.BoostSky, default_luma_global_game_settings.BoostSky, "A brighter, more colorful sky.");
      }

      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &game_settings.VideoAutoHDREnable, default_luma_global_game_settings.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");

      ImGui::BeginDisabled(game_settings.VideoAutoHDREnable <= 0.5f);
      DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &game_settings.VideoAutoHDRBoost, default_luma_global_game_settings.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      ImGui::EndDisabled();

      DrawSettingCheckbox("Dithering", "Dithering", &game_settings.Dithering, default_luma_global_game_settings.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      ImGui::Checkbox("Hide Gameplay UI", &g_hide_ui);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }
   }

#if DEVELOPMENT
   void DrawImGuiDevSettings(DeviceData& device_data) override
   {
      DrawMVDebugViewCombo(&g_mv_debug_view, {"Reactive Mask", "T&C Mask"});
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("FSR's, XeSS's and Luma TAA's reactive and transparency & composition masks from the water, glass and particles. Not saved.");
      }
      ImGui::SliderFloat("Reactive Scale", &g_sr_reactive_scale, 0.f, 4.f, "%.2f");
      ImGui::SliderFloat("Reactive Threshold", &g_sr_reactive_threshold, 0.f, 1.f, "%.2f");
      ImGui::SliderFloat("Reactive Opaque Water", &g_sr_opaque_water_reactivity, 0.f, 1.f, "%.2f");
      ImGui::TextDisabled("Reactive draws %u", g_last_frame_counters.reactive_draws);
      ImGui::Checkbox("Rigid World Previous World", &g_rigid_world_prev_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Motion of the moving rigid items (doors, props, vehicles) from their previous world; off: none. Not saved.");
      }
      ImGui::SliderInt("Bone History Max Gap", &g_bone_history_max_gap, 1, 64);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Frames a skeleton can go without a pose commit and still get its motion from the last rendered pose; past it: no motion\nthat frame (fresh or respawned). Not saved.");
      }
      ImGui::Checkbox("Morph Previous Weights", &g_morph_prev_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Motion of the blend shapes (faces, lip sync) from their previous weights; off: none. Not saved.");
      }
      ImGui::Checkbox("Upscaler Before Scene Post", &g_sr_before_post);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Upscales before the depth of field, blur, screen effects, exposure and glow; off: at the tonemap, after them. Not saved.");
      }
      ImGui::Checkbox("NVIDIA Shadows Jitter Fix", &g_nvidia_shadow_jitter_fix);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Dying Light's NVIDIA shadows drawn shifted by the jitter, so their edges don't shimmer; off: as the game draws them. Not saved.");
      }
      ImGui::Checkbox("Dequantize Grade Curves", &g_curves_dequantize);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("HDR reads the game's 8 bit grade curves smoothed within their rounding, so gradients don't band; off: as stored. Not saved.");
      }
      ImGui::Checkbox("Rigid View Model Previous World", &g_rigid_vm_prev_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Motion of the hand-held rigid items (weapons) from their engine previous transform; off: the motion of a world-static item. Not saved.");
      }
   }
#endif

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new ChromeEngineGameDeviceData;
      // The engine module created this device, so it is loaded by now
      SelectEngineBuild();
      if (g_engine_build != nullptr)
      {
         GammaRampPatch::Install();
         JitterTable::Find();
         MenuOptionAA::Find();
         EnableMotionBlurHook::Install();
         EngineFrame::Find();
         BoneHistoryPatch::Install();
         RigidViewModelHook::Install();
         MorphHook::Install();
      }
      BinkHook::Install();
      const D3D11_BUFFER_DESC view_model_desc = {.ByteWidth = sizeof(ViewModelConstants), .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_CONSTANT_BUFFER, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE};
      native_device->CreateBuffer(&view_model_desc, nullptr, &GetGameDeviceData(device_data).view_model_constants);
   }

   // Not gated on the upscaler: the first frame it draws needs the uploads that came before
   static void OnMapBufferRegion(reshade::api::device* device, reshade::api::resource resource, uint64_t offset, uint64_t size, reshade::api::map_access access, void** data)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game || access != reshade::api::map_access::write_discard || offset != 0 || !data || !*data)
         return;
      auto& game_device_data = GetGameDeviceData(*device_data);
      // Lock free: the Map hooks see every Map of the game, most of them other buffers
      if (!game_device_data.camera_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(game_device_data.camera_constants_mutex);
      game_device_data.camera_constants.OnMap(resource.handle, offset, access, data);
   }

   static void OnUnmapBufferRegion(reshade::api::device* device, reshade::api::resource resource)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& game_device_data = GetGameDeviceData(*device_data);
      if (!game_device_data.camera_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(game_device_data.camera_constants_mutex);
      game_device_data.camera_constants.OnUnmap(resource.handle);
   }

   // A destroyed registered buffer leaves the registry (its address can come back as another buffer, of another size)
   static void OnDestroyResource(reshade::api::device* device, reshade::api::resource resource)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& game_device_data = GetGameDeviceData(*device_data);
      if (!game_device_data.camera_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(game_device_data.camera_constants_mutex);
      game_device_data.camera_constants.Unregister(resource.handle);
   }

   // The engine creates (and resizes) the swapchain at its render size ("ResolutionPatch"): the back buffers get the output size
   static bool OnCreateSwapchain(reshade::api::device_api api, reshade::api::swapchain_desc& desc, void* hwnd)
   {
      const std::optional<ResolutionPatch::SizeMap> map = ResolutionPatch::GetSizeMap();
      if (!map || desc.back_buffer.texture.width != map->render_width || desc.back_buffer.texture.height != map->render_height)
         return false;
      desc.back_buffer.texture.width = map->output_width;
      desc.back_buffer.texture.height = map->output_height;
      ++ResolutionPatch::swapchain_resizes;
      return true;
   }

   // The engine's render size ("ResolutionPatch"), the output size without it. Core sets the render resolution to the swapchain's, and a
   // scale applied at runtime changes the engine's targets without resizing the swapchain: Core's scaled mirrors and the back buffer
   // rects follow this.
   static void SyncRenderResolution(DeviceData& device_data)
   {
      const std::optional<ResolutionPatch::SizeMap> map = ResolutionPatch::GetSizeMap();
      const float2 render_resolution = (map ? float2(float(map->render_width), float(map->render_height)) : device_data.output_resolution);
      if (device_data.render_resolution.x == render_resolution.x && device_data.render_resolution.y == render_resolution.y)
         return;
      device_data.render_resolution = render_resolution;
      cb_luma_global_settings.RenderSize = render_resolution;
      cb_luma_global_settings.RenderInvSize = float2(1.f / render_resolution.x, 1.f / render_resolution.y);
      device_data.cb_luma_global_settings_dirty = true;
   }

   void OnInitSwapchain(reshade::api::swapchain* swapchain) override
   {
      SyncRenderResolution(*swapchain->get_device()->get_private_data<DeviceData>());
   }

   // Once per DLL load, after "CoreMain" registered the add-on: "OnInit" can run more than once
   static void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::create_swapchain>(OnCreateSwapchain);
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::register_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<MOTION_VECTOR_SLOT, REACTIVE_SLOT, false, true>);
   }

   static void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::create_swapchain>(OnCreateSwapchain);
      reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::unregister_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::unregister_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<MOTION_VECTOR_SLOT, REACTIVE_SLOT, false, true>);
   }

   // The upscalers that read the reactive masks: FSR, XeSS (its responsive pixel mask) and Luma TAA (DLSS ignores them,
   // DLSS-Best-Practices TRN-2)
   static bool ReadsReactiveMask(SR::Type type)
   {
      return type == SR::Type::FSR || type == SR::Type::XeSS || type == SR::Type::LumaTAA;
   }

   // The game's pixel shader with Core's mask output for "mode", patched from Core's bytecode copy on first use (null if it can't be)
   static ID3D11PixelShader* GetReactivePixelShader(ID3D11Device* native_device, DeviceData& device_data, uint32_t hash, reshade::api::pipeline pipeline, MotionVectorPatch::ReactiveMode mode)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      auto& shaders = game_device_data.reactive_pixel_shaders[size_t(mode)];
      {
         const std::shared_lock lock(game_device_data.reactive_shaders_mutex);
         if (const auto it = shaders.find(hash); it != shaders.end())
            return it->second.get();
      }
      std::vector<uint8_t> patched;
      std::string error = "no bytecode";
      // The shader as created, its splice applied (the camera motion PS keep their motion output)
      if (const std::shared_ptr<Patch::PatchedShaderData> spliced = device_data.patch_context.GetShaderData(hash))
      {
         patched = MotionVectorPatch::PatchPixelShaderReactive(spliced->code.data(), spliced->code.size(), REACTIVE_LAYOUT, REACTIVE_SLOT, mode, &error);
      }
      if (patched.empty())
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
      if (!shader)
      {
         reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: reactive PS 0x{:08X} mode {} unpatched: {}", hash, int(mode), error).c_str());
      }
      // Two threads may patch the same shader: the first one stays
      const std::unique_lock lock(game_device_data.reactive_shaders_mutex);
      return shaders.try_emplace(hash, shader).first->second.get();
   }

   // A water, glass or particle draw (see "shader_hashes_reactive") onto the scene color, with its mask into the draws mask at
   // "REACTIVE_SLOT", put back after the draw. The game jitters the draw, so the mask is jittered like the color (FMSK-3). Blended
   // draws run their pixel shader's patched version: ALPHA (SRC_ALPHA / INV_SRC_ALPHA: reactivity and transparency & composition),
   // ADDITIVE (SRC_ALPHA / ONE), ADDITIVE_ONE (ONE / ONE: reactivity from the color), PREMULTIPLIED (ONE / INV_SRC_ALPHA). Water with
   // blending off draws again into the mask alone with "reactive_constant_ps" (its depth test passes the same texels: it writes no
   // depth and doesn't discard). False (the game's draw goes on as is) for any other draw: other blends, targets at the motion vector or
   // mask slots, target sizes other than the mask's.
   static bool DrawWithReactiveMask(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t pixel_shader_hash, const std::function<void()>& draw)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // The draw's trace note: why it wrote no mask
      const auto refuse = [&](std::string_view reason, std::optional<int64_t> value = std::nullopt)
      {
#if DEVELOPMENT
         Mcp::Annotate(cmd_list_data, reason, value);
#endif
         return false;
      };
      if (!game_device_data.masks_ready)
         return refuse("reactive_reject_masks_not_ready");
      if (cmd_list_data.pipeline_state_original_pixel_shader.handle == 0)
         return refuse("reactive_reject_no_pipeline");
      const D3D11_RENDER_TARGET_BLEND_DESC rt0_blend = GetRT0Blend(native_device_context);
      const bool opaque = !rt0_blend.BlendEnable;
      if (opaque && !std::ranges::contains(SHADER_HASHES_WATER, pixel_shader_hash))
         return refuse("reactive_reject_opaque");
      MotionVectorPatch::ReactiveMode mode = MotionVectorPatch::ReactiveMode::ALPHA;
      if (!opaque)
      {
         if (rt0_blend.RenderTargetWriteMask == 0 || rt0_blend.BlendOp != D3D11_BLEND_OP_ADD)
            return refuse("reactive_reject_blend_op");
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
            return refuse("reactive_reject_blend_factors");
         }
      }
      // The scene color at RT0, at the mask's size. The water and transparent passes also leave the cloud mask 1_L8_B bound at RT1
      // ("_Z1_RG11B10F_A__L8_B"), which these pixel shaders don't write: other targets stay bound as the game had them, below the
      // motion vector and mask slots.
      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
      if (!rtvs[0])
         return refuse("reactive_reject_no_target");
      const uint2 mask_size = GetViewTextureSize(game_device_data.draws_mask.rtv.get());
      static_assert(MOTION_VECTOR_SLOT < REACTIVE_SLOT && REACTIVE_SLOT + 1 == D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT);
      for (size_t i = 0; i < std::size(rtvs); i++)
      {
         if (!rtvs[i])
            continue;
         if (i >= MOTION_VECTOR_SLOT)
            return refuse("reactive_reject_target_slot", int64_t(i));
         if (GetViewTextureSize(rtvs[i].get()) != mask_size)
            return refuse("reactive_reject_size", int64_t(i));
      }

      com_ptr<ID3D11PixelShader> game_pixel_shader;
      native_device_context->PSGetShader(&game_pixel_shader, nullptr, nullptr);
      ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      std::ranges::transform(rtvs, targets, [](const auto& rtv)
         { return rtv.get(); });
      targets[REACTIVE_SLOT] = game_device_data.draws_mask.rtv.get();
      if (opaque)
      {
         // Referenced, so a shader reload can't release it while the game's draw (and its hooks) run without the lock
         com_ptr<ID3D11PixelShader> constant_shader;
         {
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            constant_shader = com_ptr<ID3D11PixelShader>(FindShader(device_data.native_pixel_shaders, SHADER_HASH_REACTIVE_CONSTANT));
         }
         if (!constant_shader)
            return refuse("reactive_reject_no_constant_shader");
         draw();
         // The mask alone: the game's blend state blends nothing at the game's targets (unbound here) and max blends the mask
         ID3D11RenderTargetView* mask_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
         mask_targets[REACTIVE_SLOT] = game_device_data.draws_mask.rtv.get();
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData, 0, 0, g_sr_opaque_water_reactivity);
         native_device_context->PSSetShader(constant_shader.get(), nullptr, 0);
         native_device_context->OMSetRenderTargets(UINT(std::size(mask_targets)), mask_targets, dsv.get());
         draw();
      }
      else
      {
         ID3D11PixelShader* const pixel_shader = GetReactivePixelShader(native_device, device_data, pixel_shader_hash, cmd_list_data.pipeline_state_original_pixel_shader, mode);
         if (!pixel_shader)
            return refuse("reactive_reject_no_patched_shader");
         native_device_context->PSSetShader(pixel_shader, nullptr, 0);
         native_device_context->OMSetRenderTargets(UINT(std::size(targets)), targets, dsv.get());
         draw();
      }
      targets[REACTIVE_SLOT] = rtvs[REACTIVE_SLOT].get();
      native_device_context->OMSetRenderTargets(UINT(std::size(targets)), targets, dsv.get());
      native_device_context->PSSetShader(game_pixel_shader.get(), nullptr, 0);
      ++g_frame_counters.reactive_draws;
#if DEVELOPMENT
      // -1: opaque water's constant mask, else the patch's "MotionVectorPatch::ReactiveMode"
      Mcp::Annotate(cmd_list_data, "reactive", opaque ? -1 : int(mode));
#endif
      return true;
   }

   // The upscalers' exposure (Luma_CE_SRInputs.hlsl "exposure_cs"), at the tonemap: its t1 texel (0, 0).x, the multiplier it applies
   // to the scene the upscaler reads. False if it wasn't written. The caller caches and restores the compute state.
   static bool WriteSRExposure(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11ShaderResourceView* tonemap_exposure_srv)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const exposure_cs = FindShader(device_data.native_compute_shaders, SHADER_HASH_SR_EXPOSURE);
      if (!exposure_cs || !tonemap_exposure_srv || !EnsureTextureViews(native_device, uint2{1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data.sr_exposure))
         return false;
      ID3D11UnorderedAccessView* const uav = game_device_data.sr_exposure.uav.get();
      native_device_context->CSSetShaderResources(0, 1, &tonemap_exposure_srv);
      native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
      native_device_context->CSSetShader(exposure_cs, nullptr, 0);
      native_device_context->Dispatch(1, 1, 1);
      // The upscaler reads it as a shader resource next
      ID3D11UnorderedAccessView* const null_uav = nullptr;
      native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
      return true;
   }

   // The HDR post process's t8: CURVES (the 256 x 1 scene grade curves curves.mat 0x372BEBAB draws, 8 bit UNORM) dequantized into
   // "dequantized_curves" (Luma_CE_Curves.hlsl), else CURVES itself (still read with float weights),
   // else null: the variant has no curves. Its slot depends on the variant (PostProcess "CURVES_T", t1-t4): the bound 256 x 1 view.
   static com_ptr<ID3D11ShaderResourceView> DequantizeCurves(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      com_ptr<ID3D11ShaderResourceView> srvs[4];
      native_device_context->PSGetShaderResources(1, 4, &srvs[0]);
      com_ptr<ID3D11ShaderResourceView> curves_srv;
      for (const com_ptr<ID3D11ShaderResourceView>& srv : srvs)
      {
         const uint2 size = srv ? GetViewTextureSize(srv.get()) : uint2{};
         if (size.x == 256 && size.y == 1)
         {
            curves_srv = srv;
            break;
         }
      }
      if (!curves_srv)
         return {};
      // The cells are 1/255 wide only in the stored UNORM values: an sRGB view would decode them first
      D3D11_SHADER_RESOURCE_VIEW_DESC curves_desc;
      curves_srv->GetDesc(&curves_desc);
      const bool is_unorm8 = curves_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || curves_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || curves_desc.Format == DXGI_FORMAT_B8G8R8X8_UNORM;
      if (!g_curves_dequantize || !is_unorm8)
         return curves_srv;

      auto& game_device_data = GetGameDeviceData(device_data);
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const dequantize_cs = FindShader(device_data.native_compute_shaders, SHADER_HASH_CURVES_DEQUANTIZE);
      if (!dequantize_cs || !EnsureTextureViews(native_device, uint2{256, 1}, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data.dequantized_curves))
         return curves_srv;
      // Drawn every frame (f_pp_curves blends its curve sets), so dequantized per post process draw: one 256 thread group
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      ID3D11ShaderResourceView* const source = curves_srv.get();
      ID3D11UnorderedAccessView* const uav = game_device_data.dequantized_curves.uav.get();
      native_device_context->CSSetShaderResources(0, 1, &source);
      native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
      native_device_context->CSSetShader(dequantize_cs, nullptr, 0);
      native_device_context->Dispatch(1, 1, 1);
      compute_state.Restore(native_device_context);
      ++g_frame_counters.curves_dequantizations;
      game_device_data.curves_frame = cb_luma_global_settings.FrameIndex;
      return game_device_data.dequantized_curves.srv;
   }

   // FSR's, XeSS's and Luma TAA's masks from the draws mask (Luma_CE_SRInputs.hlsl "masks_cs"), at the tonemap. False if they weren't
   // written. The caller caches and restores the compute state.
   static bool FillReactiveMasks(ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (!game_device_data.masks_ready)
         return false;
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const masks_cs = FindShader(device_data.native_compute_shaders, SHADER_HASH_REACTIVE_MASKS);
      if (!masks_cs)
         return false;
      const uint2 size = GetViewTextureSize(game_device_data.draws_mask.srv.get());
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, 0, 0, g_sr_reactive_scale, g_sr_reactive_threshold);
      ID3D11ShaderResourceView* const srv = game_device_data.draws_mask.srv.get();
      ID3D11UnorderedAccessView* const uavs[2] = {game_device_data.reactive_mask.uav.get(), game_device_data.transparency_mask.uav.get()};
      native_device_context->CSSetShaderResources(1, 1, &srv);
      native_device_context->CSSetUnorderedAccessViews(1, 2, uavs, nullptr);
      native_device_context->CSSetShader(masks_cs, nullptr, 0);
      native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
      ID3D11UnorderedAccessView* const null_uavs[2] = {};
      native_device_context->CSSetUnorderedAccessViews(1, 2, null_uavs, nullptr);
      game_device_data.masks_frame = cb_luma_global_settings.FrameIndex;
      return true;
   }

   // DLAA / DLSS / FSR / XeSS / Luma TAA on the scene the tonemap reads ("scene_srv", R11G11B10_FLOAT) with this frame's camera motion pass
   // inputs (motion vectors, depth and camera), at the same size, into the output size under the render scale ("ResolutionPatch"), an exposure multiplier at texel (0, 0) ("tonemap_exposure_srv": the tonemap's t1, or the last frame's)
   // and the reactive masks. False if it didn't draw (missing input, or the upscaler failed).
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, ID3D11ShaderResourceView* scene_srv, ID3D11ShaderResourceView* tonemap_exposure_srv)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (scene_srv == nullptr || !game_device_data.motion_vectors || !game_device_data.depth)
         return false;
      com_ptr<ID3D11Resource> scene_resource;
      scene_srv->GetResource(&scene_resource);
      com_ptr<ID3D11Texture2D> scene_texture;
      com_ptr<ID3D11Texture2D> mv_texture;
      if (FAILED(scene_resource->QueryInterface(&scene_texture)) || FAILED(game_device_data.motion_vectors->QueryInterface(&mv_texture)))
         return false;
      D3D11_TEXTURE2D_DESC scene_desc;
      scene_texture->GetDesc(&scene_desc);
      D3D11_TEXTURE2D_DESC mv_desc;
      mv_texture->GetDesc(&mv_desc);
      if (scene_desc.Width != mv_desc.Width || scene_desc.Height != mv_desc.Height || scene_desc.SampleDesc.Count != 1)
         return false;

      // The render scale's sizes only for the scene at the render size: else native AA
      const std::optional<ResolutionPatch::SizeMap> map = ResolutionPatch::GetSizeMap();
      const bool scaled = map && scene_desc.Width == map->render_width && scene_desc.Height == map->render_height;
      const uint2 output_size = (scaled ? uint2{map->output_width, map->output_height} : uint2{scene_desc.Width, scene_desc.Height});
      const bool output_recreated = EnsureSRTextures(native_device, &device_data, output_size, std::addressof(game_device_data.sr_output_srv));
      if (!device_data.sr_output_color || !game_device_data.sr_output_srv)
      {
         // Back to SMAA until the upscaler is picked again
         device_data.sr_suppressed = true;
         return false;
      }

      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The tonemap target is bound; the upscaler binds its own
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      const bool has_exposure = WriteSRExposure(native_device, native_device_context, device_data, tonemap_exposure_srv);
      bool drawn = false;
      {
         const SRDrawLock sr = LockSRForDraw(device_data);
         if (sr.implementation)
         {
            // The tonemap's exposure (DLSS-Best-Practices EXP-1, FSR-Best-Practices FIN-4) with the upscaler's own auto exposure off,
            // but for DLSS's presets L and M, which always auto expose (EXP-2). Default resolves to K at DLAA. Luma TAA doesn't read it.
            // NVSDK_NGX_DLSS_Hint_Render_Preset_L (12) and _M (13): nvsdk_ngx_defs.h is only visible to Core's DLSS.cpp.
            const bool dlss_auto_exposes = sr.type == SR::Type::DLSS && (dlss_render_preset == 12 || dlss_render_preset == 13);
            const bool pass_exposure = has_exposure && !dlss_auto_exposes;
            // Filled every frame the masks are on (cleared at the camera pass, which the upscaler needs): XeSS takes them at creation
            const bool pass_masks = g_sr_reactive_enable && ReadsReactiveMask(sr.type) && FillReactiveMasks(native_device_context, cmd_list_data, device_data);
            const SR::SettingsData settings_data = {
               .output_width = output_size.x,
               .output_height = output_size.y,
               .render_width = scene_desc.Width,
               .render_height = scene_desc.Height,
               .dynamic_resolution = false,
               .hdr = true,
               // Reversed Z (near = 1)
               .inverted_depth = true,
               .mvs_jittered = false,
               // UV deltas, current minus previous, y down
               .mvs_x_scale = -float(scene_desc.Width),
               .mvs_y_scale = -float(scene_desc.Height),
               // Without the tonemap's: FSR's clips highlights (Luma canon, FIN-3)
               .auto_exposure = !pass_exposure && sr.type != SR::Type::FSR,
               .exposure_texture = pass_exposure,
               .reactive_mask = pass_masks,
               .render_preset = dlss_render_preset,
            };
            sr.implementation->UpdateSettings(sr.instance_data, native_device_context, settings_data);
            const bool has_camera = game_device_data.camera_vert_fov > 0.f;
            if (!has_camera)
            {
               ++g_frame_counters.camera_cb_misses;
            }
            const SR::SuperResolutionImpl::DrawData draw_data = {
               .reset = device_data.force_reset_sr || output_recreated,
               .output_recreated = output_recreated,
               .output_color = device_data.sr_output_color.get(),
               .source_color = scene_texture.get(),
               .motion_vectors = mv_texture.get(),
               .depth_buffer = game_device_data.depth.get(),
               .exposure = (pass_exposure ? game_device_data.sr_exposure.texture.get() : nullptr),
               .bias_mask = (pass_masks ? game_device_data.reactive_mask.texture.get() : nullptr),
               .transparency_alpha = (pass_masks ? game_device_data.transparency_mask.texture.get() : nullptr),
               .render_width = scene_desc.Width,
               .render_height = scene_desc.Height,
               .jitter_x = game_device_data.jitter[0],
               .jitter_y = game_device_data.jitter[1],
               // FSR errors on a 0 FOV: 60 degrees without the camera
               .vert_fov = (has_camera ? game_device_data.camera_vert_fov : std::numbers::pi_v<float> / 3.f),
               .near_plane = (has_camera ? game_device_data.camera_near : SR::SuperResolutionImpl::DrawData{}.near_plane),
               .far_plane = (has_camera ? game_device_data.camera_far : SR::SuperResolutionImpl::DrawData{}.far_plane),
               .time_delta = game_device_data.present_time_delta,
               .frame_index = cb_luma_global_settings.FrameIndex,
            };
            drawn = sr.implementation->Draw(sr.instance_data, native_device_context, draw_data);
            // Back to SMAA until the upscaler is picked again
            device_data.sr_suppressed = !drawn;
            // Not while the SR bridge's helper starts (the color copied as it is): the next frame resets
            device_data.has_drawn_sr = drawn && sr.implementation->IsReady(sr.instance_data);
         }
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
      return drawn;
   }

   // The output size twin of a render size target ("scene_twins"), made on first use: null if it can't be
   static ChromeEngineGameDeviceData::SceneTwin* FindOrCreateSceneTwin(ID3D11Device* native_device, ChromeEngineGameDeviceData* game_device_data, ID3D11Resource* resource)
   {
      if (const auto it = game_device_data->scene_twins.find(resource); it != game_device_data->scene_twins.end())
         return &it->second;
      com_ptr<ID3D11Texture2D> original;
      if (FAILED(resource->QueryInterface(&original)))
         return nullptr;
      D3D11_TEXTURE2D_DESC desc;
      original->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1)
         return nullptr;
      desc.Width = game_device_data->scene_twins_output_size.x;
      desc.Height = game_device_data->scene_twins_output_size.y;
      desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags = 0;
      com_ptr<ID3D11Texture2D> twin;
      if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &twin)))
         return nullptr;
      return &game_device_data->scene_twins.emplace(resource, ChromeEngineGameDeviceData::SceneTwin{.original = original, .twin = twin}).first->second;
   }

   // From the upscaler before the scene's post passes to the tonemap under the render scale: "draw" with the output size twins in
   // place of the render size targets bound (made on first use, the viewport and scissor scaled to them, the depth dropped: these
   // passes don't test it) and of the textures read that have a twin written this frame, or any twin for "history_read" (the previous
   // frame's blend). Every read is at an interpolated UV (no "ld", "resinfo" or screen position in these passes, NOTES.md), so render
   // size inputs (depth, motion vectors, masks, the fractional chains) stay as they are. A render size target drawn with a depth or
   // stencil test (DOF far mask, 1_L8_A) stays at the render size. False if nothing was replaced (not drawn).
   static bool DrawWithSceneTwins(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ChromeEngineGameDeviceData* game_device_data, const std::function<void()>& draw, bool history_read)
   {
      const uint2 render_size = game_device_data->scene_twins_render_size;
      const uint2 output_size = game_device_data->scene_twins_output_size;
      const uint32_t frame = cb_luma_global_settings.FrameIndex;
      // A view of "twin" like the engine's "view" of its texture
      const auto twin_view = [&](ID3D11View* view, ID3D11Texture2D* twin) -> ID3D11View*
      {
         if (const auto it = game_device_data->scene_twin_views.find(view); it != game_device_data->scene_twin_views.end())
            return it->second.twin.get();
         com_ptr<ID3D11View> created;
         if (com_ptr<ID3D11RenderTargetView> rtv; SUCCEEDED(view->QueryInterface(&rtv)))
         {
            D3D11_RENDER_TARGET_VIEW_DESC desc;
            rtv->GetDesc(&desc);
            com_ptr<ID3D11RenderTargetView> twin_rtv;
            if (FAILED(native_device->CreateRenderTargetView(twin, &desc, &twin_rtv)) || FAILED(twin_rtv->QueryInterface(&created)))
               return nullptr;
         }
         else if (com_ptr<ID3D11ShaderResourceView> srv; SUCCEEDED(view->QueryInterface(&srv)))
         {
            D3D11_SHADER_RESOURCE_VIEW_DESC desc;
            srv->GetDesc(&desc);
            com_ptr<ID3D11ShaderResourceView> twin_srv;
            if (FAILED(native_device->CreateShaderResourceView(twin, &desc, &twin_srv)) || FAILED(twin_srv->QueryInterface(&created)))
               return nullptr;
         }
         else
         {
            return nullptr;
         }
         return game_device_data->scene_twin_views.emplace(view, ChromeEngineGameDeviceData::SceneTwinView{.original = view, .twin = created}).first->second.twin.get();
      };

      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
      ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      ID3D11RenderTargetView* twin_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      ChromeEngineGameDeviceData::SceneTwin* written_twins[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      UINT target_count = 0;
      for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
      {
         targets[i] = rtvs[i].get();
         if (targets[i] != nullptr)
         {
            target_count = i + 1;
         }
      }
      bool twin_targets_bound = rtvs[0] && GetViewTextureSize(rtvs[0].get()) == render_size;
      if (twin_targets_bound && dsv)
      {
         com_ptr<ID3D11DepthStencilState> depth_stencil_state;
         UINT stencil_ref = 0;
         native_device_context->OMGetDepthStencilState(&depth_stencil_state, &stencil_ref);
         D3D11_DEPTH_STENCIL_DESC depth_stencil_desc = {.DepthEnable = TRUE}; // The default state when none is bound
         if (depth_stencil_state)
         {
            depth_stencil_state->GetDesc(&depth_stencil_desc);
         }
         if (depth_stencil_desc.DepthEnable || depth_stencil_desc.StencilEnable)
         {
            ++g_frame_counters.scene_twin_depth_tested;
            twin_targets_bound = false;
         }
      }
      // Twins blended onto before this frame wrote them start from the engine's texture
      std::vector<std::pair<ID3D11Texture2D*, ID3D11RenderTargetView*>> refreshes;
      if (twin_targets_bound)
      {
         com_ptr<ID3D11BlendState> blend_state;
         FLOAT blend_factor[4];
         UINT sample_mask = 0;
         native_device_context->OMGetBlendState(&blend_state, blend_factor, &sample_mask);
         D3D11_BLEND_DESC blend_desc = {};
         if (blend_state)
         {
            blend_state->GetDesc(&blend_desc);
         }
         for (UINT i = 0; i < target_count; i++)
         {
            if (targets[i] == nullptr)
               continue;
            com_ptr<ID3D11Resource> resource;
            targets[i]->GetResource(&resource);
            ChromeEngineGameDeviceData::SceneTwin* const twin = FindOrCreateSceneTwin(native_device, game_device_data, resource.get());
            ID3D11View* const view = (twin != nullptr ? twin_view(targets[i], twin->twin.get()) : nullptr);
            if (view == nullptr)
               return false;
            twin_targets[i] = static_cast<ID3D11RenderTargetView*>(view);
            written_twins[i] = twin;
            if (twin->written_frame != frame && blend_desc.RenderTarget[blend_desc.IndependentBlendEnable ? i : 0].BlendEnable)
            {
               refreshes.emplace_back(twin->original.get(), twin_targets[i]);
            }
         }
      }

      ID3D11ShaderResourceView* srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
      ID3D11ShaderResourceView* twin_srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
      native_device_context->PSGetShaderResources(0, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT, srvs);
      UINT srv_count = 0;
      bool any_twin_srv = false;
      for (UINT i = 0; i < D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT; i++)
      {
         twin_srvs[i] = srvs[i];
         if (srvs[i] == nullptr)
            continue;
         srv_count = i + 1;
         com_ptr<ID3D11Resource> resource;
         srvs[i]->GetResource(&resource);
         const auto it = game_device_data->scene_twins.find(resource.get());
         if (it == game_device_data->scene_twins.end() || (it->second.written_frame != frame && !history_read))
            continue;
         if (ID3D11View* const view = twin_view(srvs[i], it->second.twin.get()))
         {
            twin_srvs[i] = static_cast<ID3D11ShaderResourceView*>(view);
            any_twin_srv = true;
         }
      }

      bool drawn = false;
      if (twin_targets_bound || any_twin_srv)
      {
         if (!refreshes.empty())
         {
            com_ptr<ID3D11VertexShader> scale_vs;
            com_ptr<ID3D11PixelShader> scale_ps;
            {
               const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
               scale_vs = com_ptr<ID3D11VertexShader>(FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Scale VS")));
               scale_ps = com_ptr<ID3D11PixelShader>(FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Scale PS")));
            }
            DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
            graphics_state.Cache(native_device_context, device_data.uav_max_count);
            for (const auto& [original, twin_rtv] : refreshes)
            {
               D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
               twin_rtv->GetDesc(&rtv_desc);
               const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, rtv_desc.Format);
               com_ptr<ID3D11ShaderResourceView> original_srv;
               if (scale_vs && scale_ps && SUCCEEDED(native_device->CreateShaderResourceView(original, &srv_desc, &original_srv)))
               {
                  DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), device_data.sampler_state_linear.get(), scale_vs.get(), scale_ps.get(), original_srv.get(), twin_rtv, output_size.x, output_size.y);
                  ++g_frame_counters.scene_twin_refreshes;
               }
            }
            graphics_state.Restore(native_device_context);
         }
         D3D11_VIEWPORT viewport = {};
         UINT viewport_count = 1;
         native_device_context->RSGetViewports(&viewport_count, &viewport);
         D3D11_RECT scissor = {};
         UINT scissor_count = 1;
         native_device_context->RSGetScissorRects(&scissor_count, &scissor);
         if (twin_targets_bound)
         {
            // Unbinds the engine's views first, so their twins' SRVs (none of a bound target) can't be bound as both
            native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(target_count, twin_targets, nullptr, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            // The edges, rounded to whole pixels as Core does
            const float scale_x = float(output_size.x) / float(render_size.x);
            const float scale_y = float(output_size.y) / float(render_size.y);
            const float left = std::round(viewport.TopLeftX * scale_x);
            const float top = std::round(viewport.TopLeftY * scale_y);
            const D3D11_VIEWPORT twin_viewport = {.TopLeftX = left, .TopLeftY = top, .Width = std::round((viewport.TopLeftX + viewport.Width) * scale_x) - left, .Height = std::round((viewport.TopLeftY + viewport.Height) * scale_y) - top, .MinDepth = viewport.MinDepth, .MaxDepth = viewport.MaxDepth};
            native_device_context->RSSetViewports(1, &twin_viewport);
            if (scissor_count != 0)
            {
               const D3D11_RECT twin_scissor = {.left = std::lround(scissor.left * scale_x), .top = std::lround(scissor.top * scale_y), .right = std::lround(scissor.right * scale_x), .bottom = std::lround(scissor.bottom * scale_y)};
               native_device_context->RSSetScissorRects(1, &twin_scissor);
            }
         }
         if (any_twin_srv)
         {
            native_device_context->PSSetShaderResources(0, srv_count, twin_srvs);
         }
         draw();
         drawn = true;
         ++g_frame_counters.scene_twin_draws;
         for (ChromeEngineGameDeviceData::SceneTwin* const twin : written_twins)
         {
            if (twin != nullptr)
            {
               twin->written_frame = frame;
            }
         }
         if (any_twin_srv)
         {
            native_device_context->PSSetShaderResources(0, srv_count, srvs);
         }
         if (twin_targets_bound)
         {
            native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(target_count, targets, dsv.get(), 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            native_device_context->RSSetViewports(viewport_count, &viewport);
            native_device_context->RSSetScissorRects(scissor_count, &scissor);
         }
      }
      for (ID3D11ShaderResourceView* const srv : srvs)
      {
         if (srv != nullptr)
         {
            srv->Release();
         }
      }
      return drawn;
   }

   // "constants" into b11's buffer, null if it can't be written. Game shaders never bind b11 (census of both caches): binding it leaves no
   // game state to put back.
   static ID3D11Buffer* UploadViewModelConstants(ID3D11DeviceContext* native_device_context, const ChromeEngineGameDeviceData& game_device_data, const ViewModelConstants& constants)
   {
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (!game_device_data.view_model_constants || FAILED(native_device_context->Map(game_device_data.view_model_constants.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         return nullptr;
      std::memcpy(mapped.pData, &constants, sizeof(constants));
      native_device_context->Unmap(game_device_data.view_model_constants.get(), 0);
      return game_device_data.view_model_constants.get();
   }

   // The engine instance record of a rigid view model draw's first instance ("RigidViewModelHook"), from both tables, into b11 for its VS
   // (Includes/CameraRelative.hlsl, which picks the entry by its current rows), with the previous camera. Without the hook, past the
   // tables or with the A/B toggle off, the entries go unwritten: the VS gives the motion of a world-static item. Draws of several
   // instances get the first one's.
   static void BindRigidViewModelConstants(ID3D11DeviceContext* native_device_context, const ChromeEngineGameDeviceData& game_device_data)
   {
      ++g_frame_counters.rigid_vm_draws;
      if (!game_device_data.view_model_constants)
         return;
      // The instance stream should be the engine's dynamic vertex buffer, 64-byte records
      static std::once_flag logged_stream;
      std::call_once(logged_stream, [&]()
         {
            com_ptr<ID3D11Buffer> instance_buffer;
            UINT stride = 0;
            UINT offset = 0;
            native_device_context->IAGetVertexBuffers(1, 1, &instance_buffer, &stride, &offset);
            reshade::log::message(reshade::log::level::info, std::format("Chrome Engine Luma: rigid view model instance stream (IA slot 1): stride {}, offset {}, first instance {}", stride, offset, last_draw_dispatch_data.first_instance).c_str()); });
      ViewModelConstants constants = {.previous_eye = game_device_data.PreviousEye()};
      const uint32_t slot = last_draw_dispatch_data.first_instance;
      if (g_rigid_vm_prev_enable && RigidViewModelHook::state == RigidViewModelHook::State::Hooked && slot < RigidViewModelHook::TABLE_SLOTS)
      {
         const uint32_t frame = EngineFrame::Get();
         bool matched = false;
         bool prev_differs = false;
         for (size_t i = 0; i < constants.rows.size(); ++i)
         {
            const RigidViewModelHook::InstanceRows& entry = RigidViewModelHook::tables[i][slot];
            if (!RigidViewModelHook::IsLive(entry, frame))
               continue;
            std::memcpy(constants.rows[i].data(), entry.current.data(), sizeof(entry.current));
            std::memcpy(constants.rows[i].data() + entry.current.size(), entry.previous.data(), sizeof(entry.previous));
            constants.written[i] = 1;
            constants.frames[i] = entry.frame;
            matched = true;
            prev_differs |= entry.previous != entry.current;
         }
         g_frame_counters.rigid_vm_matched += (matched ? 1 : 0);
         g_frame_counters.rigid_vm_prev_differs += (prev_differs ? 1 : 0);
      }
      if (ID3D11Buffer* const buffer = UploadViewModelConstants(native_device_context, game_device_data, constants))
      {
         native_device_context->VSSetConstantBuffers(VIEW_MODEL_CBUFFER_SLOT, 1, &buffer);
      }
   }

   // The engine instance records of a rigid world item draw ("RigidViewModelHook"), both tables' entry per instance, at VS
   // "INSTANCE_WORLDS_SLOT" for its VS (Includes/InstancePrevious.hlsl picks an entry by its current rows, bit for bit). Bound only when
   // an instance's previous world differs (most draws are static): else null, the VS writes no motion of its own, as in vanilla. Draws
   // through other paths than the hooked one, or past the tables, read unrelated or stale entries that their rows don't match.
   static void BindInstanceWorlds(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ChromeEngineGameDeviceData* game_device_data)
   {
      ID3D11ShaderResourceView* srv = nullptr;
      const uint32_t first_instance = last_draw_dispatch_data.first_instance;
      if (g_rigid_world_prev_enable && RigidViewModelHook::state == RigidViewModelHook::State::Hooked && first_instance < RigidViewModelHook::TABLE_SLOTS)
      {
         const uint32_t instances = (std::min)((std::max)(last_draw_dispatch_data.instance_count, 1u), RigidViewModelHook::TABLE_SLOTS - first_instance);
         const uint32_t frame = EngineFrame::Get();
         // The live entry of each instance's tables, or null
         const auto live_entry = [&](uint32_t k, size_t table) -> const RigidViewModelHook::InstanceRows*
         {
            const RigidViewModelHook::InstanceRows& entry = RigidViewModelHook::tables[table][first_instance + k];
            return (RigidViewModelHook::IsLive(entry, frame) ? &entry : nullptr);
         };
         uint32_t moving_instances = 0;
         for (uint32_t k = 0; k < instances; ++k)
         {
            bool moving = false;
            for (size_t table = 0; table < RigidViewModelHook::tables.size(); ++table)
            {
               const RigidViewModelHook::InstanceRows* const entry = live_entry(k, table);
               moving |= entry != nullptr && entry->previous != entry->current;
            }
            moving_instances += (moving ? 1 : 0);
         }
         constexpr uint32_t STRIDE = sizeof(float) * 24; // LumaInstanceWorlds
         const uint32_t entries = instances * 2;
         if (moving_instances != 0 && game_device_data->instance_worlds_capacity < entries)
         {
            game_device_data->instance_worlds.reset();
            game_device_data->instance_worlds_srv.reset();
            game_device_data->instance_worlds_capacity = 0;
            const uint32_t capacity = (std::max)(std::bit_ceil(entries), 256u);
            const D3D11_BUFFER_DESC desc = {.ByteWidth = capacity * STRIDE, .Usage = D3D11_USAGE_DYNAMIC, .BindFlags = D3D11_BIND_SHADER_RESOURCE, .CPUAccessFlags = D3D11_CPU_ACCESS_WRITE, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, .StructureByteStride = STRIDE};
            if (SUCCEEDED(native_device->CreateBuffer(&desc, nullptr, &game_device_data->instance_worlds)))
            {
               const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(game_device_data->instance_worlds.get(), DXGI_FORMAT_UNKNOWN, 0, capacity);
               if (SUCCEEDED(native_device->CreateShaderResourceView(game_device_data->instance_worlds.get(), &srv_desc, &game_device_data->instance_worlds_srv)))
               {
                  game_device_data->instance_worlds_capacity = capacity;
               }
            }
         }
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (moving_instances != 0 && game_device_data->instance_worlds_capacity >= entries && SUCCEEDED(native_device_context->Map(game_device_data->instance_worlds.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         {
            // Entries without a live record stay zero: no row matches them
            auto* const worlds = static_cast<std::byte*>(mapped.pData);
            std::memset(worlds, 0, size_t(entries) * STRIDE);
            for (uint32_t k = 0; k < instances; ++k)
            {
               for (size_t table = 0; table < RigidViewModelHook::tables.size(); ++table)
               {
                  const RigidViewModelHook::InstanceRows* const entry = live_entry(k, table);
                  if (entry == nullptr)
                     continue;
                  std::byte* const destination = worlds + (size_t(k) * 2 + table) * STRIDE;
                  std::memcpy(destination, entry->current.data(), sizeof(entry->current));
                  std::memcpy(destination + sizeof(entry->current), entry->previous.data(), sizeof(entry->previous));
               }
            }
            native_device_context->Unmap(game_device_data->instance_worlds.get(), 0);
            srv = game_device_data->instance_worlds_srv.get();
            ++g_frame_counters.rigid_world_moving_draws;
            g_frame_counters.rigid_world_moving_instances += moving_instances;
         }
      }
      // Most draws are static: clear the slot only after a bind
      if (srv != nullptr || game_device_data->instance_worlds_bound)
      {
         native_device_context->VSSetShaderResources(INSTANCE_WORLDS_SLOT, 1, &srv);
         game_device_data->instance_worlds_bound = srv != nullptr;
      }
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      const auto is_back_buffer_bound = [&]()
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         if (rtv == nullptr)
            return false;
         com_ptr<ID3D11Resource> resource;
         rtv->GetResource(&resource);
         const std::shared_lock lock(device_data.mutex);
         return device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(resource.get()));
      };

      // The drawn mesh as "relative_projection_meshes" keys it
      const auto drawn_mesh = []()
      {
         return std::array<int64_t, 3>{last_draw_dispatch_data.index_count, last_draw_dispatch_data.first_index, last_draw_dispatch_data.vertex_offset};
      };

      auto& game_device_data = GetGameDeviceData(device_data);
      if (game_device_data.scene_mip_bias != 0.f && !is_custom_pass)
      {
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(0, nullptr, &dsv);
         if (dsv.get() != game_device_data.last_dsv.get())
         {
            game_device_data.last_dsv = dsv;
            game_device_data.last_dsv_is_scene = dsv && GetViewTextureSize(dsv.get()) == uint2{uint32_t(device_data.render_resolution.x), uint32_t(device_data.render_resolution.y)};
         }
         const bool scene = game_device_data.last_dsv_is_scene && !game_device_data.upscaled && !game_device_data.post_tonemap;
         if (scene != game_device_data.scene_mip_bias_applied)
         {
            game_device_data.scene_mip_bias_applied = scene;
            ++g_frame_counters.scene_mip_bias_switches;
            // Swaps the bound samplers before this draw
            SetTextureMipLodBias(native_device_context, device_data, (scene ? game_device_data.scene_mip_bias : 0.f), &cmd_list_data);
         }
      }
      if (ResolutionPatch::state == ResolutionPatch::State::Patched)
      {
         // The tonemap's mirror and the chain from it at the output size whether the upscaler drew this frame or not (a frame without it
         // would leave a render size mirror for the session): without one, the scaled viewports stretch the frame
         cmd_list_data.force_scale = true;
         // The engine draws onto the back buffer (the final copy, the HUD, the menus, Bink) with render size viewports and scissors, which
         // Core scales only for its scaled mirrors
         {
            com_ptr<ID3D11RenderTargetView> rt0;
            native_device_context->OMGetRenderTargets(1, &rt0, nullptr);
            if (rt0.get() != game_device_data.last_rt0.get())
            {
               game_device_data.last_rt0 = rt0;
               game_device_data.last_rt0_is_back_buffer = is_back_buffer_bound();
            }
         }
         if (game_device_data.last_rt0_is_back_buffer)
         {
            const float scale_x = device_data.output_resolution.x / device_data.render_resolution.x;
            const float scale_y = device_data.output_resolution.y / device_data.render_resolution.y;
            D3D11_VIEWPORT viewport = {};
            UINT viewport_count = 1;
            native_device_context->RSGetViewports(&viewport_count, &viewport);
            if (viewport.Width > 0.f && std::memcmp(&viewport, &game_device_data.back_buffer_viewport, sizeof(viewport)) != 0)
            {
               // The edges, rounded to whole pixels as Core does
               const float left = std::round(viewport.TopLeftX * scale_x);
               const float top = std::round(viewport.TopLeftY * scale_y);
               viewport.Width = std::round((viewport.TopLeftX + viewport.Width) * scale_x) - left;
               viewport.Height = std::round((viewport.TopLeftY + viewport.Height) * scale_y) - top;
               viewport.TopLeftX = left;
               viewport.TopLeftY = top;
               native_device_context->RSSetViewports(1, &viewport);
               game_device_data.back_buffer_viewport = viewport;
               ++g_frame_counters.back_buffer_rect_scales;
            }
            D3D11_RECT scissor = {};
            UINT scissor_count = 1;
            native_device_context->RSGetScissorRects(&scissor_count, &scissor);
            if (scissor.right > scissor.left && std::memcmp(&scissor, &game_device_data.back_buffer_scissor, sizeof(scissor)) != 0)
            {
               scissor = {.left = std::lround(scissor.left * scale_x), .top = std::lround(scissor.top * scale_y), .right = std::lround(scissor.right * scale_x), .bottom = std::lround(scissor.bottom * scale_y)};
               native_device_context->RSSetScissorRects(1, &scissor);
               game_device_data.back_buffer_scissor = scissor;
               ++g_frame_counters.back_buffer_rect_scales;
            }
         }
         // The engine binds the render size depth with the output size mirrors of the tonemap's chain after the tonemap (DI/DIR
         // "_Z1_RGBA8_SRGB_A": post grade, film grain, scope, "lpp", UI scenes, blood, fades; DL "_CLR__STD_RENDER"). D3D11 requires
         // equal sizes. A draw that tests neither depth nor stencil is drawn without the depth. One that does (DI's item highlights)
         // is clipped to the depth's size: drawn at the render size into a cleared target, then stretched onto the mirror, the same
         // result for an additive blend (the engine's ONE ADD destination); the others are only counted.
         if (game_device_data.post_tonemap && !is_custom_pass && original_draw_dispatch_func != nullptr)
         {
            com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            com_ptr<ID3D11DepthStencilView> dsv;
            native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
            const uint2 render_size = {uint32_t(device_data.render_resolution.x), uint32_t(device_data.render_resolution.y)};
            const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
            if (rtvs[0] && dsv && GetViewTextureSize(dsv.get()) == render_size && GetViewTextureSize(rtvs[0].get()) == output_size)
            {
               com_ptr<ID3D11DepthStencilState> depth_stencil_state;
               UINT stencil_ref = 0;
               native_device_context->OMGetDepthStencilState(&depth_stencil_state, &stencil_ref);
               D3D11_DEPTH_STENCIL_DESC depth_stencil_desc = {.DepthEnable = TRUE}; // The default state when none is bound
               if (depth_stencil_state)
               {
                  depth_stencil_state->GetDesc(&depth_stencil_desc);
               }
               if (!depth_stencil_desc.DepthEnable && !depth_stencil_desc.StencilEnable)
               {
                  ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                  UINT target_count = 0;
                  for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; i++)
                  {
                     targets[i] = rtvs[i].get();
                     if (targets[i] != nullptr)
                     {
                        target_count = i + 1;
                     }
                  }
                  ++g_frame_counters.depth_pass_unbound;
                  native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(target_count, targets, nullptr, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
                  (*original_draw_dispatch_func)();
                  native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(target_count, targets, dsv.get(), 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
                  return DrawOrDispatchOverrideType::Replaced;
               }
               const D3D11_RENDER_TARGET_BLEND_DESC blend = GetRT0Blend(native_device_context);
               const bool additive = blend.BlendEnable && blend.DestBlend == D3D11_BLEND_ONE && blend.BlendOp == D3D11_BLEND_OP_ADD && blend.DestBlendAlpha == D3D11_BLEND_ONE && blend.BlendOpAlpha == D3D11_BLEND_OP_ADD;
               com_ptr<ID3D11VertexShader> scale_vs;
               com_ptr<ID3D11PixelShader> scale_ps;
               {
                  const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
                  scale_vs = com_ptr<ID3D11VertexShader>(FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Scale VS")));
                  scale_ps = com_ptr<ID3D11PixelShader>(FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Scale PS")));
               }
               if (additive && !game_device_data.additive_blend)
               {
                  D3D11_BLEND_DESC desc = {};
                  desc.RenderTarget[0] = {.BlendEnable = TRUE, .SrcBlend = D3D11_BLEND_ONE, .DestBlend = D3D11_BLEND_ONE, .BlendOp = D3D11_BLEND_OP_ADD, .SrcBlendAlpha = D3D11_BLEND_ZERO, .DestBlendAlpha = D3D11_BLEND_ONE, .BlendOpAlpha = D3D11_BLEND_OP_ADD, .RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL};
                  native_device->CreateBlendState(&desc, &game_device_data.additive_blend);
               }
               const bool supported = additive && !rtvs[1] && scale_vs && scale_ps && game_device_data.additive_blend &&
                                      EnsureTextureViews(native_device, render_size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data.depth_pass_target);
               if (supported)
               {
                  ++g_frame_counters.depth_pass_draws;
                  DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
                  graphics_state.Cache(native_device_context, device_data.uav_max_count);
                  // The viewport and scissor at the render size: Core scaled them for the mirror (edges past the render size)
                  D3D11_VIEWPORT viewport = {};
                  UINT viewport_count = 1;
                  native_device_context->RSGetViewports(&viewport_count, &viewport);
                  D3D11_RECT scissor = {};
                  UINT scissor_count = 1;
                  native_device_context->RSGetScissorRects(&scissor_count, &scissor);
                  if (viewport.TopLeftX + viewport.Width > device_data.render_resolution.x || viewport.TopLeftY + viewport.Height > device_data.render_resolution.y)
                  {
                     const float scale_x = device_data.render_resolution.x / device_data.output_resolution.x;
                     const float scale_y = device_data.render_resolution.y / device_data.output_resolution.y;
                     viewport = {.TopLeftX = std::round(viewport.TopLeftX * scale_x), .TopLeftY = std::round(viewport.TopLeftY * scale_y), .Width = std::round(viewport.Width * scale_x), .Height = std::round(viewport.Height * scale_y), .MinDepth = viewport.MinDepth, .MaxDepth = viewport.MaxDepth};
                     scissor = {.left = std::lround(scissor.left * scale_x), .top = std::lround(scissor.top * scale_y), .right = std::lround(scissor.right * scale_x), .bottom = std::lround(scissor.bottom * scale_y)};
                     native_device_context->RSSetViewports(1, &viewport);
                     native_device_context->RSSetScissorRects(1, &scissor);
                  }
                  constexpr FLOAT clear_color[4] = {};
                  native_device_context->ClearRenderTargetView(game_device_data.depth_pass_target.rtv.get(), clear_color);
                  ID3D11RenderTargetView* const target = game_device_data.depth_pass_target.rtv.get();
                  native_device_context->OMSetRenderTargets(1, &target, dsv.get());
                  (*original_draw_dispatch_func)();
                  DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), game_device_data.additive_blend.get(), device_data.sampler_state_linear.get(), scale_vs.get(), scale_ps.get(), game_device_data.depth_pass_target.srv.get(), rtvs[0].get(), output_size.x, output_size.y);
                  graphics_state.Restore(native_device_context);
                  return DrawOrDispatchOverrideType::Replaced;
               }
               ++g_frame_counters.depth_pass_unsupported;
            }
         }
      }
      // DL's NVIDIA shadows under the jitter: the full screen quad shifted by it ("shader_hashes_nvidia_shadow"). Below half a pixel it still
      // covers every pixel center.
      if (original_shader_hashes.Contains(shader_hashes_nvidia_shadow))
      {
         if (!g_nvidia_shadow_jitter_fix || original_draw_dispatch_func == nullptr || (game_device_data.jitter[0] == 0.f && game_device_data.jitter[1] == 0.f))
            return DrawOrDispatchOverrideType::None;
         D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
         UINT viewport_count = ARRAYSIZE(viewports);
         native_device_context->RSGetViewports(&viewport_count, viewports);
         // The scene's (the render size): the pass the jitter applies to
         if (viewport_count == 0 || viewports[0].Width != device_data.render_resolution.x || viewports[0].Height != device_data.render_resolution.y)
            return DrawOrDispatchOverrideType::None;
         D3D11_VIEWPORT shifted = viewports[0];
         shifted.TopLeftX += game_device_data.jitter[0];
         shifted.TopLeftY += game_device_data.jitter[1];
         native_device_context->RSSetViewports(1, &shifted);
         (*original_draw_dispatch_func)();
         native_device_context->RSSetViewports(viewport_count, viewports);
         ++g_frame_counters.nvidia_shadow_shifts;
         return DrawOrDispatchOverrideType::Replaced;
      }
      // XeGTAO replaces the blur Y dispatch, which writes the HBAO chain's only output. While it does, the passes before it are skipped.
      if (original_shader_hashes.Contains(shader_hashes_hbao_skipped))
      {
         // Only while XeGTAO can still run at blur Y: a shader reload would otherwise leave blur Y the last frame's inputs. Checked on
         // the frame's first skipped pass, not on each.
         if (!g_gtao_enable || !game_device_data.gtao_succeeded)
            return DrawOrDispatchOverrideType::None;
         if (const uint32_t frame_index = cb_luma_global_settings.FrameIndex; game_device_data.gtao_shaders_checked_frame != frame_index)
         {
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            game_device_data.gtao_succeeded = HasXeGTAOShaders(device_data);
            if (!game_device_data.gtao_succeeded)
               return DrawOrDispatchOverrideType::None;
            game_device_data.gtao_shaders_checked_frame = frame_index;
         }
         ++g_frame_counters.gtao_native_skips;
         return DrawOrDispatchOverrideType::Skip;
      }
      if (original_shader_hashes.Contains(SHADER_HASH_HBAO_BLUR_Y, reshade::api::shader_stage::compute))
      {
         game_device_data.gtao_succeeded = g_gtao_enable && native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && RunXeGTAO(native_device, native_device_context, cmd_list_data, device_data);
         updated_cbuffers = updated_cbuffers || game_device_data.gtao_succeeded;
         return game_device_data.gtao_succeeded ? DrawOrDispatchOverrideType::Replaced : DrawOrDispatchOverrideType::None;
      }
      // The G-buffer's RT2 (view space normals) for XeGTAO, from this frame's first G-buffer draw (4 targets) on the immediate context,
      // while XeGTAO runs (it did last frame: the game's AO may be off)
      const auto capture_gtao_normals = [&]()
      {
         if (!g_gtao_enable || game_device_data.gtao_normals || cb_luma_global_settings.FrameIndex - game_device_data.gtao_last_frame > 1 || native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
            return;
         std::array<com_ptr<ID3D11RenderTargetView>, 4> rtvs;
         native_device_context->OMGetRenderTargets(UINT(rtvs.size()), &rtvs[0], nullptr);
         if (!rtvs[2] || !rtvs[3])
            return;
         D3D11_RENDER_TARGET_VIEW_DESC desc;
         rtvs[2]->GetDesc(&desc);
         if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM && desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D)
         {
            rtvs[2]->GetResource(&game_device_data.gtao_normals);
         }
      };
      if (original_shader_hashes.Contains(shader_hashes_viewmodel_vs))
      {
         capture_gtao_normals();
         ++g_frame_counters.viewmodel_replaced_draws;
         // The previous camera for their motion
         if (ID3D11Buffer* const buffer = UploadViewModelConstants(native_device_context, game_device_data, {.previous_eye = game_device_data.PreviousEye()}))
         {
            native_device_context->VSSetConstantBuffers(VIEW_MODEL_CBUFFER_SLOT, 1, &buffer);
         }
         return DrawOrDispatchOverrideType::None;
      }
      // Before the camera-cancel PS trap: their PS is one of those, but the spliced VS gets the full motion
      if (original_shader_hashes.Contains(shader_hashes_viewmodel_rigid_vs))
      {
         capture_gtao_normals();
         BindRigidViewModelConstants(native_device_context, game_device_data);
         if (last_draw_dispatch_data.indexed)
         {
            if (game_device_data.relative_projection_meshes.empty())
            {
               com_ptr<ID3D11Buffer> view;
               native_device_context->VSGetConstantBuffers(2, 1, &view);
               if (view)
               {
                  CopyConstantBuffer(native_device, native_device_context, view.get(), std::addressof(game_device_data.relative_projection_view));
               }
            }
            game_device_data.relative_projection_meshes.push_back(drawn_mesh());
         }
         return DrawOrDispatchOverrideType::None;
      }
      if (original_shader_hashes.Contains(SHADER_HASH_HIGHLIGHT_VS, reshade::api::shader_stage::vertex))
      {
         ++g_frame_counters.highlight_draws;
         const bool relative = last_draw_dispatch_data.indexed && std::ranges::contains(game_device_data.relative_projection_meshes, drawn_mesh());
         ID3D11Buffer* const view = (relative ? game_device_data.relative_projection_view.get() : nullptr);
         native_device_context->VSSetConstantBuffers(HIGHLIGHT_VIEW_CBUFFER_SLOT, 1, &view);
         g_frame_counters.highlight_relative_draws += (view != nullptr ? 1 : 0);
         return DrawOrDispatchOverrideType::None;
      }
      if (original_shader_hashes.Contains(SHADER_HASH_FAN_VS, reshade::api::shader_stage::vertex))
      {
         ++g_frame_counters.fan_draws;
         BindInstanceWorlds(native_device, native_device_context, &game_device_data);
         if (original_draw_dispatch_func == nullptr || original_shader_hashes.pixel_shaders.empty())
            return DrawOrDispatchOverrideType::None;
         // The material constants as bound (a pooled buffer, maybe at an offset): rows 0..3
         com_ptr<ID3D11Buffer> material_constants;
         UINT first_constant = 0;
         UINT constant_count = 0;
         com_ptr<ID3D11DeviceContext1> native_device_context1;
         if (SUCCEEDED(native_device_context->QueryInterface(&native_device_context1)))
         {
            native_device_context1->VSGetConstantBuffers1(0, 1, &material_constants, &first_constant, &constant_count);
         }
         else
         {
            native_device_context->VSGetConstantBuffers(0, 1, &material_constants);
         }
         // The fan's world: its first instance's current rows, from the newest live engine record
         struct FanKey
         {
            uint64_t pixel_shader = 0;
            std::array<float, 12> rows = {};
         };
         static_assert(sizeof(FanKey) == sizeof(uint64_t) + sizeof(float) * 12, "hashed as bytes: no padding");
         FanKey fan_key = {.pixel_shader = original_shader_hashes.pixel_shaders[0]};
         const RigidViewModelHook::InstanceRows* newest = nullptr;
         const uint32_t first_instance = last_draw_dispatch_data.first_instance;
         if (RigidViewModelHook::state == RigidViewModelHook::State::Hooked && first_instance < RigidViewModelHook::TABLE_SLOTS)
         {
            const uint32_t engine_frame = EngineFrame::Get();
            for (const auto& table : RigidViewModelHook::tables)
            {
               const RigidViewModelHook::InstanceRows& entry = table[first_instance];
               if (RigidViewModelHook::IsLive(entry, engine_frame) && (newest == nullptr || int32_t(entry.frame - newest->frame) > 0))
               {
                  newest = &entry;
               }
            }
         }
         if (newest != nullptr)
         {
            fan_key.rows = newest->current;
         }
         else
         {
            ++g_frame_counters.fan_unkeyed_draws;
         }
         auto& rotations = game_device_data.fan_rotations[std::hash<std::string_view>{}(std::string_view(reinterpret_cast<const char*>(&fan_key), sizeof(fan_key)))];
         const uint32_t frame = cb_luma_global_settings.FrameIndex;
         const size_t previous_index = (frame - 1) & 1;
         ID3D11Buffer* previous = (g_rigid_world_prev_enable && rotations.frames[previous_index] == frame - 1 ? rotations.buffers[previous_index].get() : nullptr);
         g_frame_counters.fan_previous_draws += (previous ? 1 : 0);
         native_device_context->VSSetConstantBuffers(FAN_PREVIOUS_ROTATION_CBUFFER_SLOT, 1, &previous);
         (*original_draw_dispatch_func)();
         ID3D11Buffer* const unbound = nullptr;
         native_device_context->VSSetConstantBuffers(FAN_PREVIOUS_ROTATION_CBUFFER_SLOT, 1, &unbound);
         const size_t current_index = frame & 1;
         if (material_constants && rotations.frames[current_index] != frame)
         {
            constexpr UINT ROTATION_BYTES = 4 * 16;
            auto& copy = rotations.buffers[current_index];
            if (!copy)
            {
               const D3D11_BUFFER_DESC desc = {.ByteWidth = ROTATION_BYTES, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
               native_device->CreateBuffer(&desc, nullptr, &copy);
            }
            D3D11_BUFFER_DESC source_desc;
            material_constants->GetDesc(&source_desc);
            const UINT source_offset = first_constant * 16;
            if (copy && source_offset + ROTATION_BYTES <= source_desc.ByteWidth)
            {
               const D3D11_BOX box = {.left = source_offset, .top = 0, .front = 0, .right = source_offset + ROTATION_BYTES, .bottom = 1, .back = 1};
               native_device_context->CopySubresourceRegion(copy.get(), 0, 0, 0, 0, material_constants.get(), 0, &box);
               rotations.frames[current_index] = frame;
            }
         }
         return DrawOrDispatchOverrideType::Replaced;
      }
      if (original_shader_hashes.Contains(shader_hashes_rigid_world_vs))
      {
         capture_gtao_normals();
         ++g_frame_counters.rigid_world_draws;
         BindInstanceWorlds(native_device, native_device_context, &game_device_data);
         return DrawOrDispatchOverrideType::None;
      }
      if (original_shader_hashes.Contains(shader_hashes_viewmodel_camera_cancel_ps))
      {
         // A camera-cancel VS the offline census missed or couldn't match: its draws keep the vanilla motion (no previous bones)
         ++g_frame_counters.viewmodel_unreplaced_draws;
#if DEVELOPMENT
         static std::shared_mutex unreplaced_mutex;
         static std::unordered_set<uint32_t> unreplaced_vertex_shaders;
         const uint32_t vertex_shader = original_shader_hashes.vertex_shaders[0];
         bool is_new = false;
         {
            const std::unique_lock lock(unreplaced_mutex);
            is_new = unreplaced_vertex_shaders.insert(vertex_shader).second;
         }
         if (is_new)
         {
            reshade::log::message(reshade::log::level::warning, std::format("Chrome Engine Luma: view model PS 0x{:08X} drawn with the unreplaced VS 0x{:08X}", original_shader_hashes.pixel_shaders[0], vertex_shader).c_str());
         }
#endif
         return DrawOrDispatchOverrideType::None;
      }
      if (original_shader_hashes.Contains(SHADER_HASH_CAMERA_MOTION_VECTORS, reshade::api::shader_stage::pixel))
      {
         ++g_frame_counters.camera_pass_draws;
         com_ptr<ID3D11RenderTargetView> mv_rtv;
         native_device_context->OMGetRenderTargets(1, &mv_rtv, nullptr);
         com_ptr<ID3D11ShaderResourceView> depth_srv;
         native_device_context->PSGetShaderResources(0, 1, &depth_srv);
         if (mv_rtv != nullptr && depth_srv != nullptr)
         {
            game_device_data.motion_vectors.reset();
            game_device_data.depth.reset();
            mv_rtv->GetResource(&game_device_data.motion_vectors);
            depth_srv->GetResource(&game_device_data.depth);
            game_device_data.depth_srv = depth_srv;
            // SMAA T2x's velocity, recreated when the texture changes
            if (game_device_data.t2x_active && !ViewIsOn(game_device_data.motion_vectors_srv.get(), game_device_data.motion_vectors.get()))
            {
               game_device_data.motion_vectors_srv.reset();
               native_device->CreateShaderResourceView(game_device_data.motion_vectors.get(), nullptr, &game_device_data.motion_vectors_srv);
            }
         }
         // The reactive masks' draws come after this pass: their target, cleared for them
         game_device_data.masks_ready = false;
         if (mv_rtv != nullptr && g_sr_active && g_sr_reactive_enable && ReadsReactiveMask(device_data.sr_type))
         {
            const uint2 mv_size = GetViewTextureSize(mv_rtv.get());
            const bool created = EnsureTextureViews(native_device, mv_size, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data.draws_mask) &&
                                 EnsureTextureViews(native_device, mv_size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data.reactive_mask) &&
                                 EnsureTextureViews(native_device, mv_size, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data.transparency_mask);
            if (created)
            {
               constexpr float zero[4] = {};
               native_device_context->ClearRenderTargetView(game_device_data.draws_mask.rtv.get(), zero);
               game_device_data.masks_ready = true;
            }
            else
            {
               game_device_data.ReleaseReactiveMasks();
            }
         }
         // The per-view b2's projection at c30..c33, column vectors (clip = M * p), and camera position at c13: its latest upload,
         // uploaded again after this draw. Its pooled buffer is registered here, so one isn't copied until its next upload.
         constexpr size_t PROJECTION_OFFSET = 30 * 16;
         constexpr size_t EYE_OFFSET = 13 * 16;
         com_ptr<ID3D11Buffer> camera_buffer;
         native_device_context->PSGetConstantBuffers(2, 1, &camera_buffer);
         std::array<float, 16> projection = {};
         bool has_projection = false;
         std::array<float, 4> eye = {};
         if (camera_buffer)
         {
            const std::lock_guard lock(game_device_data.camera_constants_mutex);
            const std::vector<uint8_t>* const upload = game_device_data.camera_constants.Latest(game_device_data.camera_constants.Register(camera_buffer.get()));
            if (upload && upload->size() >= PROJECTION_OFFSET + sizeof(projection))
            {
               std::memcpy(projection.data(), upload->data() + PROJECTION_OFFSET, sizeof(projection));
               has_projection = true;
               std::memcpy(eye.data(), upload->data() + EYE_OFFSET, 3 * sizeof(float));
               eye[3] = 1.f;
            }
         }
         if (!game_device_data.eye_updated)
         {
            game_device_data.previous_eye = game_device_data.eye;
            game_device_data.eye = eye;
            game_device_data.eye_updated = true;
         }
         // The camera pass replacement projects relative to the camera, with the previous camera from here (else the stock math). Every
         // later upload this frame carries the same previous camera: the camera motion PS bind this buffer as it is.
         if (ID3D11Buffer* const buffer = UploadViewModelConstants(native_device_context, game_device_data, {.previous_eye = game_device_data.PreviousEye()}))
         {
            native_device_context->PSSetConstantBuffers(VIEW_MODEL_CBUFFER_SLOT, 1, &buffer);
            g_frame_counters.camera_pass_previous_eyes += (game_device_data.PreviousEye()[3] != 0.f ? 1 : 0);
         }
         // The camera motion PS's inputs: this pass's constants as they are now (pooled buffers, uploaded again later this frame)
         const auto copy_constants = [&](UINT slot, com_ptr<ID3D11Buffer>* copy)
         {
            com_ptr<ID3D11Buffer> source;
            native_device_context->PSGetConstantBuffers(slot, 1, &source);
            return source && CopyConstantBuffer(native_device, native_device_context, source.get(), copy);
         };
         game_device_data.motion_vectors_rtv = mv_rtv;
         game_device_data.camera_motion_ready = mv_rtv != nullptr && copy_constants(2, std::addressof(game_device_data.camera_view_copy)) && copy_constants(0, std::addressof(game_device_data.camera_motion_copy));
         if (!has_projection)
            return DrawOrDispatchOverrideType::None;
         // The jitter this frame's scene was drawn with: clip xy += (c30.z, c31.z) * z, w = -z. The engine builds a frame's view before the
         // previous present writes the jitter table, so the scene runs one jitter behind the table (measured live): the upscaler and the
         // NVIDIA shadows take this one.
         game_device_data.jitter = {-projection[2] * device_data.render_resolution.x * 0.5f, projection[6] * device_data.render_resolution.y * 0.5f};
         const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(projection.data(), /*row_vectors*/ false);
         // Reversed Z (device depth 1 at near, 0 at far), which Core's near/far don't handle; infinite far: near x 1e6 like Core's
         const double near_plane = camera.depth_b / (1.0 - camera.depth_a);
         if (!(camera.vert_fov > 0.0 && near_plane > 0.0 && std::isfinite(near_plane)))
            return DrawOrDispatchOverrideType::None;
         game_device_data.camera_vert_fov = float(camera.vert_fov);
         game_device_data.camera_near = float(near_plane);
         game_device_data.camera_far = float(camera.depth_a > 1e-6 ? -camera.depth_b / camera.depth_a : near_plane * 1e6);
         if (std::abs(game_device_data.camera_vert_fov - game_device_data.logged_vert_fov) > 0.01f * game_device_data.camera_vert_fov || std::abs(game_device_data.camera_near - game_device_data.logged_near) > 0.01f * game_device_data.camera_near)
         {
            game_device_data.logged_vert_fov = game_device_data.camera_vert_fov;
            game_device_data.logged_near = game_device_data.camera_near;
            reshade::log::message(reshade::log::level::info,
               std::format("Chrome Engine Luma: camera vertical FOV {:.2f} degrees, near {:.4f}, far {:.1f}", game_device_data.camera_vert_fov * 180.0 / M_PI, game_device_data.camera_near, game_device_data.camera_far).c_str());
         }
         return DrawOrDispatchOverrideType::None;
      }
      if (original_shader_hashes.Contains(SHADER_HASH_POSTER_DECAL, reshade::api::shader_stage::pixel))
      {
         if (original_draw_dispatch_func == nullptr)
            return DrawOrDispatchOverrideType::None;
         // Drawn without RT3 (1_RG16F_MV), so the camera motion under the posters stays
         ++g_frame_counters.poster_rt3_unbinds;
         std::array<com_ptr<ID3D11RenderTargetView>, 4> rtvs;
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(UINT(rtvs.size()), &rtvs[0], &dsv);
         std::array<ID3D11RenderTargetView*, 4> bound_rtvs = {rtvs[0].get(), rtvs[1].get(), rtvs[2].get(), nullptr};
         // UAVs kept as bound
         native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(UINT(bound_rtvs.size()), bound_rtvs.data(), dsv.get(), 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
         (*original_draw_dispatch_func)();
         bound_rtvs[3] = rtvs[3].get();
         native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(UINT(bound_rtvs.size()), bound_rtvs.data(), dsv.get(), 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
         return DrawOrDispatchOverrideType::Replaced;
      }
      if (original_shader_hashes.Contains(shader_hashes_game_smaa))
      {
         if (!game_device_data.upscaled && !game_device_data.smaa_drawn)
            return DrawOrDispatchOverrideType::None;
         // The tonemap drew from the upscaler's output, or Luma's SMAA ran on it: its target (1_RGBA8_SRGB_B), which motion blur and
         // postprocess read next, keeps it
         ++g_frame_counters.smaa_skipped_draws;
         return DrawOrDispatchOverrideType::Skip;
      }
      if (original_shader_hashes.Contains(SHADER_HASH_TONEMAP, reshade::api::shader_stage::pixel))
      {
         ++g_frame_counters.tonemap_draws;
         game_device_data.post_tonemap = true;
         device_data.has_drawn_main_post_processing = true;
         game_device_data.scene_srv.reset();
         native_device_context->PSGetShaderResources(0, 1, &game_device_data.scene_srv);
         // The last pass reading the scene twins
         const bool scene_twins = game_device_data.scene_twins_active;
         game_device_data.scene_twins_active = false;
         if (original_draw_dispatch_func == nullptr)
            return DrawOrDispatchOverrideType::None;
         const auto draw_tonemap = [&]()
         {
            if (is_custom_pass)
            {
               SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
               SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData);
               updated_cbuffers = true;
            }
            if (!scene_twins || !DrawWithSceneTwins(native_device, native_device_context, device_data, &game_device_data, *original_draw_dispatch_func, false))
            {
               (*original_draw_dispatch_func)();
            }
         };
         // "upscaled": already, before the scene's post passes
         bool drawn = false;
         if (g_sr_active && !game_device_data.upscaled)
         {
            const com_ptr<ID3D11ShaderResourceView> scene_srv = game_device_data.scene_srv;
            com_ptr<ID3D11ShaderResourceView> exposure_srv;
            native_device_context->PSGetShaderResources(1, 1, &exposure_srv);
            if (DrawUpscaler(native_device, native_device_context, cmd_list_data, device_data, scene_srv.get(), exposure_srv.get()))
            {
               ++g_frame_counters.sr_draws;
               game_device_data.upscaled = true;
               // The tonemap reads the scene once, at t0: drawn here from the upscaler's output, then the engine's view goes back, as the
               // engine may still count it bound
               ID3D11ShaderResourceView* const sr_output_srv = game_device_data.sr_output_srv.get();
               native_device_context->PSSetShaderResources(0, 1, &sr_output_srv);
               draw_tonemap();
               ID3D11ShaderResourceView* const original_scene_srv = scene_srv.get();
               native_device_context->PSSetShaderResources(0, 1, &original_scene_srv);
               drawn = true;
            }
         }
         if (scene_twins && !drawn)
         {
            draw_tonemap();
            drawn = true;
         }
         // The twins written this frame, scaled back into the engine's textures: the readers after the tonemap and the next frame's
         // (DL's "rfr_last") find what vanilla leaves there
         if (scene_twins)
         {
            com_ptr<ID3D11VertexShader> scale_vs;
            com_ptr<ID3D11PixelShader> scale_ps;
            {
               const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
               scale_vs = com_ptr<ID3D11VertexShader>(FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Scale VS")));
               scale_ps = com_ptr<ID3D11PixelShader>(FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Scale PS")));
            }
            DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
            graphics_state.Cache(native_device_context, device_data.uav_max_count);
            const uint32_t frame = cb_luma_global_settings.FrameIndex;
            const uint2 render_size = game_device_data.scene_twins_render_size;
            for (const auto& [view, twin_view] : game_device_data.scene_twin_views)
            {
               com_ptr<ID3D11RenderTargetView> original_rtv;
               if (!scale_vs || !scale_ps || FAILED(twin_view.original->QueryInterface(&original_rtv)))
                  continue;
               com_ptr<ID3D11Resource> resource;
               original_rtv->GetResource(&resource);
               const auto it = game_device_data.scene_twins.find(resource.get());
               if (it == game_device_data.scene_twins.end() || it->second.written_frame != frame || it->second.copied_back_frame == frame)
                  continue;
               ChromeEngineGameDeviceData::SceneTwin& twin = it->second;
               if (!twin.twin_srv)
               {
                  D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
                  original_rtv->GetDesc(&rtv_desc);
                  const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, rtv_desc.Format);
                  native_device->CreateShaderResourceView(twin.twin.get(), &srv_desc, &twin.twin_srv);
               }
               if (twin.twin_srv)
               {
                  DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), device_data.sampler_state_linear.get(), scale_vs.get(), scale_ps.get(), twin.twin_srv.get(), original_rtv.get(), render_size.x, render_size.y);
                  twin.copied_back_frame = frame;
                  ++g_frame_counters.scene_twin_copies_back;
               }
            }
            graphics_state.Restore(native_device_context);
         }
         // Luma's SMAA (never with an upscaler), or RCAS on the upscaler's output
         const bool smaa = game_device_data.smaa_active && !game_device_data.upscaled;
         if (!smaa && !(g_sr_active && g_rcas_sharpness > 0.f))
            return drawn ? DrawOrDispatchOverrideType::Replaced : DrawOrDispatchOverrideType::None;
         if (!drawn)
         {
            draw_tonemap();
         }
         DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         graphics_state.Cache(native_device_context, device_data.uav_max_count);
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         game_device_data.smaa_drawn = RunPostTonemapAA(native_device, native_device_context, cmd_list_data, device_data, smaa);
         compute_state.Restore(native_device_context);
         graphics_state.Restore(native_device_context);
         return DrawOrDispatchOverrideType::Replaced;
      }
      if (original_shader_hashes.Contains(SHADER_HASH_NVDOF_FIRST, reshade::api::shader_stage::pixel))
      {
         game_device_data.nvdof_frame = cb_luma_global_settings.FrameIndex;
      }
      if (game_device_data.scene_twins_active && !is_custom_pass && original_draw_dispatch_func != nullptr && DrawWithSceneTwins(native_device, native_device_context, device_data, &game_device_data, *original_draw_dispatch_func, original_shader_hashes.Contains(SHADER_HASH_PREVIOUS_BLEND, reshade::api::shader_stage::pixel)))
         return DrawOrDispatchOverrideType::Replaced;
      if (original_shader_hashes.Contains(SHADER_HASH_EXPOSURE_AVERAGE, reshade::api::shader_stage::pixel))
      {
         game_device_data.previous_exposure_srv.reset();
         native_device_context->PSGetShaderResources(1, 1, &game_device_data.previous_exposure_srv);
         return DrawOrDispatchOverrideType::None;
      }
      if (original_shader_hashes.Contains(shader_hashes_scene_post_first))
      {
         // The last frame's views: the scene, the same texture this frame (its size checked against this frame's motion vectors), and the
         // last frame's exposure (this frame's metering comes after these passes)
         if (!g_sr_active || !g_sr_before_post || game_device_data.upscaled || !game_device_data.scene_srv || !game_device_data.previous_exposure_srv)
            return DrawOrDispatchOverrideType::None;
         com_ptr<ID3D11Resource> scene_resource;
         game_device_data.scene_srv->GetResource(&scene_resource);
         // Under the render scale, the upscaler's output goes into the scene's output size twin, from which the passes up to the tonemap
         // draw ("DrawWithSceneTwins")
         ChromeEngineGameDeviceData::SceneTwin* scene_twin = nullptr;
         if (const std::optional<ResolutionPatch::SizeMap> map = ResolutionPatch::GetSizeMap())
         {
            if (game_device_data.nvdof_frame == cb_luma_global_settings.FrameIndex - 1)
            {
               ++g_frame_counters.scene_twin_nvdof_waits;
               return DrawOrDispatchOverrideType::None;
            }
            const uint2 render_size = {map->render_width, map->render_height};
            const uint2 output_size = {map->output_width, map->output_height};
            if (game_device_data.scene_twins_render_size != render_size || game_device_data.scene_twins_output_size != output_size)
            {
               game_device_data.ReleaseSceneTwins();
               game_device_data.scene_twins_render_size = render_size;
               game_device_data.scene_twins_output_size = output_size;
            }
            if (GetViewTextureSize(game_device_data.scene_srv.get()) != render_size)
               return DrawOrDispatchOverrideType::None;
            scene_twin = FindOrCreateSceneTwin(native_device, &game_device_data, scene_resource.get());
            if (scene_twin == nullptr)
               return DrawOrDispatchOverrideType::None;
         }
         ID3D11Resource* const scene_target = (scene_twin != nullptr ? static_cast<ID3D11Resource*>(scene_twin->twin.get()) : scene_resource.get());
         if (!ViewIsOn(game_device_data.scene_rtv.get(), scene_target))
         {
            game_device_data.scene_rtv.reset();
            if (FAILED(native_device->CreateRenderTargetView(scene_target, nullptr, &game_device_data.scene_rtv)))
               return DrawOrDispatchOverrideType::None;
         }
         com_ptr<ID3D11VertexShader> copy_vs;
         com_ptr<ID3D11PixelShader> copy_ps;
         {
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            copy_vs = com_ptr<ID3D11VertexShader>(FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS")));
            copy_ps = com_ptr<ID3D11PixelShader>(FindShader(device_data.native_pixel_shaders, SHADER_HASH_SCENE_WRITE_BACK));
         }
         // Checked before the upscaler draws: once it has, the tonemap mustn't draw it again
         if (!copy_vs || !copy_ps || !DrawUpscaler(native_device, native_device_context, cmd_list_data, device_data, game_device_data.scene_srv.get(), game_device_data.previous_exposure_srv.get()))
            return DrawOrDispatchOverrideType::None;
         ++g_frame_counters.sr_draws;
         ++g_frame_counters.sr_before_post_draws;
         game_device_data.upscaled = true;
         // Back into the scene (R11G11B10_FLOAT, dithered to its steps), which every later pass reads
         DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
         graphics_state.Cache(native_device_context, device_data.uav_max_count);
         const uint2 size = GetViewTextureSize(game_device_data.scene_rtv.get());
         DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs.get(), copy_ps.get(), game_device_data.sr_output_srv.get(), game_device_data.scene_rtv.get(), size.x, size.y);
         graphics_state.Restore(native_device_context);
         if (scene_twin == nullptr)
            return DrawOrDispatchOverrideType::None;
         scene_twin->written_frame = cb_luma_global_settings.FrameIndex;
         game_device_data.scene_twin = scene_twin->twin;
         game_device_data.scene_twins_active = true;
         game_device_data.scene_twins_frame = cb_luma_global_settings.FrameIndex;
         if (original_draw_dispatch_func != nullptr && DrawWithSceneTwins(native_device, native_device_context, device_data, &game_device_data, *original_draw_dispatch_func, original_shader_hashes.Contains(SHADER_HASH_PREVIOUS_BLEND, reshade::api::shader_stage::pixel)))
            return DrawOrDispatchOverrideType::Replaced;
         return DrawOrDispatchOverrideType::None;
      }
      if (original_shader_hashes.Contains(shader_hashes_camera_motion_ps) && original_draw_dispatch_func != nullptr && game_device_data.camera_motion_ready)
      {
         const D3D11_RENDER_TARGET_BLEND_DESC rt0_blend = GetRT0Blend(native_device_context);
         const bool alpha_blended = rt0_blend.BlendEnable && rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD;
         com_ptr<ID3D11RenderTargetView> rt0;
         native_device_context->OMGetRenderTargets(1, &rt0, nullptr);
         if ((!rt0_blend.BlendEnable || alpha_blended) && rt0 && GetViewTextureSize(rt0.get()) == GetViewTextureSize(game_device_data.motion_vectors_rtv.get()))
         {
            ID3D11Buffer* const constants[] = {game_device_data.camera_view_copy.get(), game_device_data.camera_motion_copy.get(), game_device_data.view_model_constants.get()};
            static_assert(CAMERA_MOTION_COPY_CBUFFER_SLOT == CAMERA_VIEW_COPY_CBUFFER_SLOT + 1 && VIEW_MODEL_CBUFFER_SLOT == CAMERA_VIEW_COPY_CBUFFER_SLOT + 2);
            native_device_context->PSSetConstantBuffers(CAMERA_VIEW_COPY_CBUFFER_SLOT, UINT(std::size(constants)), constants);
            // With the motion vectors at their slot, whatever else is bound (the reactive draw binds its mask, then draws the replacement or
            // its reactive patch, both writing the motion, and opaque water again with "reactive_constant_ps", which doesn't)
            const std::function<void()> draw = [&]()
            {
               com_ptr<ID3D11PixelShader> pixel_shader;
               native_device_context->PSGetShader(&pixel_shader, nullptr, nullptr);
               com_ptr<ID3D11PixelShader> reactive_constant_shader;
               {
                  const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
                  reactive_constant_shader = com_ptr<ID3D11PixelShader>(FindShader(device_data.native_pixel_shaders, SHADER_HASH_REACTIVE_CONSTANT));
               }
               if (pixel_shader == reactive_constant_shader)
               {
                  (*original_draw_dispatch_func)();
                  return;
               }
               com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
               com_ptr<ID3D11DepthStencilView> dsv;
               native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
               ID3D11RenderTargetView* targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
               std::ranges::transform(rtvs, targets, [](const auto& rtv)
                  { return rtv.get(); });
               targets[MOTION_VECTOR_SLOT] = game_device_data.motion_vectors_rtv.get();
               native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, dsv.get(), 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
               (*original_draw_dispatch_func)();
               targets[MOTION_VECTOR_SLOT] = rtvs[MOTION_VECTOR_SLOT].get();
               native_device_context->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, targets, dsv.get(), 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
            };
            ++g_frame_counters.camera_motion_draws;
            if (!original_shader_hashes.Contains(shader_hashes_reactive) || !DrawWithReactiveMask(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], draw))
            {
               draw();
            }
            return DrawOrDispatchOverrideType::Replaced;
         }
      }
      if (original_shader_hashes.Contains(shader_hashes_reactive))
      {
         if (original_draw_dispatch_func == nullptr || !DrawWithReactiveMask(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], *original_draw_dispatch_func))
            return DrawOrDispatchOverrideType::None;
         return DrawOrDispatchOverrideType::Replaced;
      }
      if (original_shader_hashes.Contains(shader_hashes_post_process))
      {
         ++g_frame_counters.post_process_draws;
         if (GetShaderDefineCompiledNumericalValue(char_ptr_crc32("TONEMAP_TYPE")) < 1)
            return DrawOrDispatchOverrideType::None;
         const com_ptr<ID3D11ShaderResourceView> curves_srv = DequantizeCurves(native_device, native_device_context, device_data);
         if (!curves_srv)
            return DrawOrDispatchOverrideType::None;
         ID3D11ShaderResourceView* const curves = curves_srv.get();
         native_device_context->PSSetShaderResources(8, 1, &curves);
         if (original_draw_dispatch_func == nullptr)
            return DrawOrDispatchOverrideType::None;
         (*original_draw_dispatch_func)();
         // Next frame's dequantization writes it as a UAV
         ID3D11ShaderResourceView* const null_srv = nullptr;
         native_device_context->PSSetShaderResources(8, 1, &null_srv);
         return DrawOrDispatchOverrideType::Replaced;
      }
      if (std::ranges::contains(SHADER_HASHES_BINK, original_shader_hashes.pixel_shaders[0]))
      {
         ++g_frame_counters.bink_draws;
         // On the back buffer the video is under the UI's composition scale: CustomData1 = 1 pre-scales it. CustomData2 = 1 decodes
         // limited range (Bink 1), set on every draw so the scene target doesn't inherit a stale value.
         const bool is_back_buffer = is_back_buffer_bound();
         const bool is_bink1 = BinkHook::IsBink1();
         if (is_back_buffer)
         {
            ++g_frame_counters.bink_back_buffer_draws;
         }
         if (is_bink1)
         {
            ++g_frame_counters.bink1_draws;
         }
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, is_back_buffer ? 1u : 0u, is_bink1 ? 1u : 0u);
         updated_cbuffers = true;
         return DrawOrDispatchOverrideType::None;
      }
      // Every game draw onto the back buffer is UI (HUD, menus, text): the final copy and Bink are replaced shaders (custom passes)
      if (g_hide_ui && !is_custom_pass && is_back_buffer_bound())
      {
         ++g_frame_counters.hidden_ui_draws;
         return DrawOrDispatchOverrideType::Skip;
      }

      const bool is_windowed_copy = original_shader_hashes.Contains(SHADER_HASH_COPY_GAMMA_WINDOWED, reshade::api::shader_stage::pixel);
      if (!is_custom_pass || (!is_windowed_copy && !original_shader_hashes.Contains(SHADER_HASH_COPY, reshade::api::shader_stage::pixel)))
         return DrawOrDispatchOverrideType::None;
      // Shared by many copies: only the one onto the swapchain is the final copy. Core binds LumaData with CustomData1 = 0 for the others.
      if (!is_back_buffer_bound())
         return DrawOrDispatchOverrideType::None;

      if (is_windowed_copy)
      {
         ++g_frame_counters.final_copies_windowed;
      }
      else
      {
         ++g_frame_counters.final_copies;
      }
      com_ptr<ID3D11ShaderResourceView> source_srv;
      native_device_context->PSGetShaderResources(0, 1, &source_srv);
      if (source_srv != nullptr)
      {
         D3D11_SHADER_RESOURCE_VIEW_DESC source_desc;
         source_srv->GetDesc(&source_desc);
         if (source_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
         {
            ++g_frame_counters.final_copy_fp16_sources;
         }
      }
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, 1);
      updated_cbuffers = true;
      return DrawOrDispatchOverrideType::None;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      if (g_frame_counters.tonemap_draws != 0)
      {
         g_frames_without_post_process += (g_frame_counters.post_process_draws == 0 ? 1 : 0);
         g_frames_without_final_copy += ((g_frame_counters.final_copies + g_frame_counters.final_copies_windowed) == 0 ? 1 : 0);
      }
      SyncRenderResolution(device_data);
      GetGameDeviceData(device_data).last_rt0.reset();
      GetGameDeviceData(device_data).last_rt0_is_back_buffer = false;
      GetGameDeviceData(device_data).last_dsv.reset();
      GetGameDeviceData(device_data).last_dsv_is_scene = false;
      g_frame_counters.scene_twins = uint32_t(GetGameDeviceData(device_data).scene_twins.size());
      g_last_frame_counters = g_frame_counters;
      g_frame_counters = {};
      g_last_frame_counters.rigid_vm_hook_calls = g_engine_thread_counters.rigid_vm_hook_calls.exchange(0, std::memory_order_relaxed);
      g_last_frame_counters.rigid_vm_slots_written = g_engine_thread_counters.rigid_vm_slots_written.exchange(0, std::memory_order_relaxed);
      g_last_frame_counters.bone_history_commits = g_engine_thread_counters.bone_history_commits.exchange(0, std::memory_order_relaxed);
      g_last_frame_counters.bone_history_repeat_commits = g_engine_thread_counters.bone_history_repeat_commits.exchange(0, std::memory_order_relaxed);
      g_last_frame_counters.bone_history_gap_commits = g_engine_thread_counters.bone_history_gap_commits.exchange(0, std::memory_order_relaxed);
      g_last_frame_counters.morph_hook_calls = g_engine_thread_counters.morph_hook_calls.exchange(0, std::memory_order_relaxed);
      g_last_frame_counters.morph_previous_builds = g_engine_thread_counters.morph_previous_builds.exchange(0, std::memory_order_relaxed);
      g_last_frame_counters.morph_union_overflows = g_engine_thread_counters.morph_union_overflows.exchange(0, std::memory_order_relaxed);

      auto& game_device_data = GetGameDeviceData(device_data);
      // Without a camera pass this frame, the next frame's view model draws have no previous camera
      if (g_last_frame_counters.camera_pass_draws == 0)
      {
         game_device_data.eye = {};
      }
      game_device_data.eye_updated = false;
      game_device_data.camera_motion_ready = false;
      game_device_data.relative_projection_meshes.clear();
      std::erase_if(game_device_data.fan_rotations, [](const auto& item)
         {
            const auto& [key, rotations] = item;
            const uint32_t frame = cb_luma_global_settings.FrameIndex;
            return frame - rotations.frames[0] > 2 && frame - rotations.frames[1] > 2; });
      game_device_data.motion_vectors_rtv.reset();
#if DEVELOPMENT
      // The camera motion pass (1_RG16F_MV) runs only with the game's AA or motion blur on. "MenuOptionAA" forces
      // the AA on with an upscaler or Luma SMAA.
      com_ptr<ID3D11Texture2D> mv_texture;
      if (game_device_data.motion_vectors)
      {
         game_device_data.motion_vectors->QueryInterface(&mv_texture);
      }
      UpdateMVDebugView(device_data, g_mv_debug_view, mv_texture.get(), true, {game_device_data.reactive_mask.texture.get(), game_device_data.transparency_mask.texture.get()});
#endif
      // FSR's frame time delta for the next frame: the last present interval, up to a quarter second (a hitch or a pause)
      const auto present_time = std::chrono::steady_clock::now();
      if (game_device_data.last_present_time != std::chrono::steady_clock::time_point{})
      {
         const float present_interval = std::chrono::duration<float>(present_time - game_device_data.last_present_time).count();
         game_device_data.present_time_delta = (present_interval > 0.f ? (std::min)(present_interval, 0.25f) : -1.f);
      }
      game_device_data.last_present_time = present_time;
      // The reactive masks go once nothing used them for a while (DLSS, the masks off, no upscaler)
      if (!game_device_data.masks_ready && game_device_data.draws_mask.texture && cb_luma_global_settings.FrameIndex - game_device_data.masks_frame > IDLE_RELEASE_FRAMES)
      {
         game_device_data.ReleaseReactiveMasks();
      }
      game_device_data.masks_ready = false;
      game_device_data.gtao_normals.reset();
      // XeGTAO's scratch goes once it hasn't run for a while (XeGTAO or the game's AO off, menus)
      if (game_device_data.gtao_last_frame != 0 && cb_luma_global_settings.FrameIndex - game_device_data.gtao_last_frame > IDLE_RELEASE_FRAMES)
      {
         game_device_data.gtao_last_frame = 0;
         game_device_data.gtao_scratch = {};
      }
      game_device_data.motion_vectors.reset();
      game_device_data.depth.reset();
      game_device_data.depth_srv.reset();
      game_device_data.camera_vert_fov = 0.f;
      game_device_data.upscaled = false;
      game_device_data.smaa_drawn = false;
      game_device_data.post_tonemap = false;
      // A frame without the tonemap leaves them active
      game_device_data.scene_twins_active = false;
      // The engine's textures they hold go with the render scale, or once unused for a while (the upscaler at the tonemap, menus)
      if (!game_device_data.scene_twins.empty() && (!ResolutionPatch::GetSizeMap() || cb_luma_global_settings.FrameIndex - game_device_data.scene_twins_frame > IDLE_RELEASE_FRAMES))
      {
         game_device_data.ReleaseSceneTwins();
      }
      // The upscaler's history restarts after any frame the upscaler didn't draw (menus, loading, just picked); the selection is fixed
      // here for the next frame, whose view setup reads the jitter table written now
      g_sr_active = LatchSRFrame(device_data);
      // Luma SMAA gives way to an upscaler. It needs the jitter table: the game's AA is forced on (the camera pass: the predication's
      // depth, T2x's motion vectors), whose jitter only T2x keeps. T2x's phase is the next frame's (Core increments the index after this).
      game_device_data.smaa_active = g_smaa_enable && !g_sr_active && JitterTable::table != nullptr;
      const bool t2x_was_active = game_device_data.t2x_active;
      game_device_data.t2x_active = game_device_data.smaa_active && g_smaa_t2x;
      game_device_data.t2x_phase = game_device_data.t2x_frames.Phase(game_device_data.t2x_active, cb_luma_global_settings.FrameIndex + 1);
      if (t2x_was_active && !game_device_data.t2x_active)
      {
         game_device_data.t2x_frames.Release();
         game_device_data.motion_vectors_srv.reset();
      }
      if (game_device_data.dequantized_curves.texture && cb_luma_global_settings.FrameIndex - game_device_data.curves_frame > IDLE_RELEASE_FRAMES)
      {
         game_device_data.dequantized_curves = {};
      }
      // The SMAA chain's textures go once it hasn't run for a while (an upscaler, SMAA off, menus)
      if (game_device_data.smaa_gamma_input.texture && cb_luma_global_settings.FrameIndex - game_device_data.smaa_frame > IDLE_RELEASE_FRAMES)
      {
         game_device_data.smaa_gamma_input = {};
         game_device_data.rcas_input = {};
         game_device_data.smaa_output = {};
         game_device_data.smaa_predication = {};
         game_device_data.tonemap_target_srv.reset();
      }
      float mip_lod_bias = 0.f;
      if (g_sr_active)
      {
         game_device_data.jitter = {};
         {
            const SRDrawLock sr = LockSRForDraw(device_data);
            if (sr.implementation && sr.implementation->IsReady(sr.instance_data))
            {
               game_device_data.jitter = GetSRJitter(device_data, sr.instance_data);
            }
         }
         JitterTable::Write(game_device_data.jitter);
         MenuOptionAA::Force();
         mip_lod_bias = SR::GetMipLODBias(device_data.sr_type, device_data.render_resolution.y, device_data.output_resolution.y);
      }
      else if (game_device_data.smaa_active)
      {
         // T2x: the two phase jitter (see "SMAAT2xFrames::JitterShift"); 1x and T2x's first frame: none
         const float shift = (game_device_data.t2x_phase >= 0 ? SMAAT2xFrames::JitterShift(game_device_data.t2x_phase) : 0.f);
         game_device_data.jitter = {shift, shift};
         JitterTable::Write(game_device_data.jitter);
         MenuOptionAA::Force();
      }
      else
      {
         // The engine's own two jitters, left to it
         game_device_data.jitter = {};
         JitterTable::Restore();
         MenuOptionAA::Restore();
      }
      // The scene's draws apply it ("scene_mip_bias"); the frame starts with the game's mips
      game_device_data.scene_mip_bias = mip_lod_bias;
      game_device_data.scene_mip_bias_applied = false;
      SetTextureMipLodBias(nullptr, device_data, 0.f);
      // None picked: Core freed its upscaler output, our view of it goes too (recreated when an upscaler is picked again)
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false))
      {
         game_device_data.sr_output_srv.reset();
         game_device_data.sr_exposure = {};
         game_device_data.ReleaseReactiveMasks();
      }
#if DEVELOPMENT
      const std::shared_lock lock(device_data.mutex);
      g_mirrored_resources = uint32_t(device_data.resource_upgrades.original_resources_to_mirrored_upgraded_resources.size());
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"%s\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, improves SMAA anti-aliasing (with T2x) and replaces the game's HBAO with XeGTAO or GT-VBAO, plus 16x anisotropic filtering.\n"
         "Enable Ambient Occlusion in the game's settings for XeGTAO to apply.\n"
         "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
         "Thanks to the Luma team and contributors.\n"
         "If you enjoy it, consider donating.",
         g_game_name);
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
      std::string exe = System::GetProcessExecutableName();
      for (auto& c : exe)
      {
         c = (char)tolower((unsigned char)c);
      }
      if (exe.find("riptide") != std::string::npos)
      {
         g_game_name = "Dead Island Riptide Definitive Edition";
         g_settings_folder = L"DeadIslandRiptideDE";
      }
      else if (exe.find("dyinglight") != std::string::npos)
      {
         g_game_name = "Dying Light";
         g_settings_folder = L"DyingLight";
         g_dying_light = true;
         g_gtao_final_value_power = 0.9f;
         g_gtvbao_final_value_power = 0.45f;
      }
      Globals::SetGlobals(PROJECT_NAME, std::format("{} Luma mod", g_game_name).c_str(), "", 1);
      Globals::DEVELOPMENT_STATE = Globals::ModDevelopmentState::WorkInProgress;

      // R8G8B8A8_UNORM_SRGB swapchain -> R16G16B16A16_FLOAT
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      // The "Reset Gamma Ramp" button, in case "GammaRampPatch" can't patch an unknown engine build
      allow_disabling_gamma_ramp = true;

      // 1_RGBA8_SRGB_B (tonemap target), _A (SMAA, motion blur and postprocess target, then the UI) and _PRV_A (SMAA T2x history) clip the
      // tonemapped frame. They are R8G8B8A8_TYPELESS with UNORM and sRGB views at the swapchain size, but so are the G-buffer targets
      // (1_RGBA8_SPC/_DIF), whose material shaders rely on the UNORM clamp: upgrade by writer, not by format (The Witcher 2).
      // The tonemap seeds _B; the chain then mirrors every same-format, swapchain-size target a draw writes while reading a mirror: _A (from
      // the SMAA blend, motion blur and postprocess), _PRV_A (the history copy of _A). The views keep their format family: every one of them
      // maps to R16G16B16A16_FLOAT, so the sRGB encode/decode is gone and the targets store what the shaders see, linear values. Every
      // reader/writer of these targets the engine binds through sRGB views behaves as vanilla; one binding a UNORM view would now see linear
      // instead of sRGB-encoded values (candidates: SMAA edge/blend weight, motion blur, film grain mix, fade/blood/scope, UI materials).
      // The chain could also catch another R8G8B8A8_TYPELESS swapchain-size target a draw writes while a mirror is still bound to any
      // slot (Core doesn't check the shader reads it): "ce.mirrored_resources" counts the mirrors.
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      enable_indirect_texture_format_upgrades = true;
      texture_format_upgrades_on_creation = false;
      enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectAndIndirectDependencies;
      texture_upgrade_formats = {reshade::api::format::r8g8b8a8_typeless};
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;
      auto_texture_format_upgrade_shader_hashes[SHADER_HASH_TONEMAP] = {.rtv_slots = {0}};
      // An entry without slots stops the chain at this shader: SMAA's blend weights go into 1_RGBA8_DIF, a G-buffer target; its edges
      // are 0/1 and gain nothing from fp16 (a 4th mirror, seen live)
      auto_texture_format_upgrade_shader_hashes[SHADER_HASH_SMAA_EDGE_DETECTION] = {};
      auto_texture_format_upgrade_shader_hashes[SHADER_HASH_SMAA_BLEND_WEIGHT] = {};

      // 16x anisotropy plus Core's mip bias offset: 0 without an upscaler, else on the scene's draws ("scene_mip_bias").
      // "force_upgrade_linear_samplers": many materials read one or two of their textures with MIN_MAG_MIP_LINEAR samplers (DL G-buffer
      // 0x0AF35588 t1, 0x66A09F3D t2), which Core otherwise leaves without the bias (MIP-1, MIP-2).
      enable_samplers_upgrade = true;
      samplers_upgrade_mode = 4;
      force_upgrade_linear_samplers = true;

      for (const uint32_t hash : SHADER_HASHES_POST_PROCESS)
      {
         redirected_shader_hashes["PostProcess"].emplace(Shader::Hash_NumToStr(hash));
      }
      // Every build's wind VS (one file, disjoint hashes): the build isn't known before the device
      for (const EngineBuild* const build : ENGINE_BUILDS)
      {
         for (const uint32_t hash : build->rigid_world_wind_vs)
         {
            redirected_shader_hashes["RigidWorldWindVS"].emplace(Shader::Hash_NumToStr(hash));
         }
      }

      game = new ChromeEngineGame();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      GammaRampPatch::Uninstall();
      ResolutionPatch::Uninstall();
      JitterTable::Restore();
      // No "MenuOptionAA::Restore": it calls the game's option setter, game code unsafe to run under the loader lock at exit. Present
      // already restores the option whenever the upscaler and Luma SMAA turn off.
      EnableMotionBlurHook::Uninstall();
      BinkHook::Uninstall();
      BoneHistoryPatch::Uninstall();
      RigidViewModelHook::Uninstall();
      MorphHook::Uninstall();
      ChromeEngineGame::UnregisterEvents();
   }

   // FALSE when the add-on didn't register with ReShade: then no events either
   if (CoreMain(hModule, ul_reason_for_call, lpReserved) && ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      ChromeEngineGame::RegisterEvents();
#if DEVELOPMENT
      // ReShade loads the add-ons at the engine's first device (its adapter enumeration), before the engine reads video.scr for the
      // window (both logs, 2026-12-11): the patch must be in by then, so not at "OnCreateDevice". The exe imports the engine module.
      reshade::get_config_value(nullptr, NAME, "RenderScale", g_render_scale);
      SelectEngineBuild();
      ResolutionPatch::Install(g_settings_folder);
      // The tonemap's mirror at the output size, and the chain from it (_A, _PRV_A, render sized like the engine's targets), with the
      // viewports and scissors of their draws: everything from the tonemap on draws at the output size
      if (ResolutionPatch::state == ResolutionPatch::State::Patched)
      {
         auto_texture_format_upgrade_shader_hashes[SHADER_HASH_TONEMAP].scale = true;
         texture_format_upgrades_2d_size_filters |= (uint32_t)TextureFormatUpgrades2DSizeFilters::RenderResolution;
      }
#endif
   }

   return TRUE;
}
