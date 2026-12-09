#define GAME_KUNG_FU_PANDA 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 1
// The output clamps patch the bytecode ("PatchShaderBytecodeSync"); Core's "SceneMotionVectors" reads the shaders from the patch context
#define LUMA_PATCH_BYTECODE_SYNC 1
// Makes "original_draw_dispatch_func" non-null: the scene's draws run again with the motion vector shaders
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// A "Super Resolution" choice next to the SR bridge's DLSS, FSR and XeSS, drawn in process on any GPU
#define ENABLE_LUMA_TAA 1
// Optional sharpening of the upscaler's or SMAA's output (DLSS-Best-Practices SHP-2)
#define ENABLE_RCAS 1
// SMAA ULTRA (1x or T2x) at the scene's end (see "RunSMAA"); Core registers its 6 passes from "Luma_SMAA_impl.hlsl"
#define ENABLE_SMAA 1
// SMAA's area texture without the U-shape smoothing (see "Luma_SMAA_impl.hlsl")
#define SMAA_SMOOTH_U_SHAPES 0

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\motion_vector_patch.h"
#include "..\..\Core\includes\scene_motion_vectors.h"
#include "..\..\Core\includes\patched_draws.h"
#include "..\..\Core\includes\coverage_patch.h"

#include <d3d9.h> // The game's device (see "GammaRamp")

// Generated from the offline dgVoodoo hash maps, both dgVoodoo builds
#include "WriterPixelShaders.h"  // "apply_pixel_shaders": the material writers, whose first draws mirror the back buffer to fp16
#include "ForwardPixelShaders.h" // The output clamps: "BLEND_INPUT" on the forward draws, "SATURATE" on the bloom chain
#include "PostPixelShaders.h"    // The post passes per role, and the 2.81.3 -> 2.87.6 pairs
#include "MotionVectorPatches.h" // The vc4 rows of the motion vector patch

// Kung Fu Panda (2008, PC) is x86 Luxoflux NGL on D3D9, run through dgVoodoo (D3D9 -> D3D11), so every hash is a dgVoodoo translation:
// 2.87.6 emits ps_5_0, the Linux zip's 2.81.3 ps_4_0 twins ("pixel_shader_hashes_from_v281"). The code is adapted from the Dead Space
// Trilogy mod (its Dead Space 1 path): HDR display map, gamma ramp, DLAA / FSR / XeSS / Luma TAA from Core's motion vector patch, SMAA
// 1x/T2x, RCAS.

using KFP::apply_pixel_shaders;
using KFP::blend_input_pixel_shaders;
// The passes that read the scene copy (bright passes, bloom chain, composites, depth of field), 2.87.6 hashes. The first of them ends the
// scene for the upscalers; the last output sized one writes the frame ("post_target").
using KFP::post_pixel_shaders;
using KFP::saturate_pixel_shaders;
// dgVoodoo 2.81.3 (ps_4_0) translations of the passes keyed by one hash below, read as their 2.87 hash (the same D3D9 blob)
using KFP::pixel_shader_hashes_from_v281;
// "std::ranges::binary_search" lookups
static_assert(std::ranges::is_sorted(apply_pixel_shaders) && std::ranges::is_sorted(blend_input_pixel_shaders) && std::ranges::is_sorted(saturate_pixel_shaders) &&
              std::ranges::is_sorted(post_pixel_shaders));

// Hashes proven live (dgVoodoo 2.87.6), with their 2.81.3 twins
constexpr uint32_t VIDEO_PS = KFP::video_pixel_shaders[0]; // Bink, BT.601 limited range planar Y'CbCr ("KFP_Video")
constexpr uint32_t VIDEO_V281_PS = KFP::video_pixel_shaders[1];
// dgVoodoo's present blit ("KFP_Present"), and its variant with the colour adjustment and gamma ramp ("KFP_PresentRamp") it takes while
// the game's ramp isn't identity (before "GammaRamp::Install"; with the scRGB swap chain every frame presents through a blit). The same
// bytecode in 2.87.6 and 2.81.3.
constexpr uint32_t PRESENT_BLIT_PS = 0x880A17D3;
constexpr uint32_t PRESENT_RAMP_BLIT_PS = 0x97C61073;
constexpr uint32_t BLOOM_COMPOSITE_PS = KFP::composite_pixel_shaders[0]; // scene + bloom * 1.5 (gameplay, "KFP_Composite")
constexpr uint32_t BLOOM_COMPOSITE_V281_PS = KFP::composite_pixel_shaders[1];
constexpr uint32_t COLOR_FILTER_COMPOSITE_PS = KFP::color_filter_pixel_shaders[0]; // scene + bloom * 1.5, then the ColorFilter grade (cutscenes, "KFP_ColorFilter")
constexpr uint32_t COLOR_FILTER_COMPOSITE_V281_PS = KFP::color_filter_pixel_shaders[1];
constexpr uint32_t DOF_PS = KFP::dof_pixel_shaders[0]; // After the ColorFilter composite (cutscenes)
// The bloom chain's 16-tap box: downsamples the scene copy and upsamples the bloom ("KFP_BloomDownsample")
constexpr uint32_t BLOOM_BOX_PS = KFP::bloom_blur_pixel_shaders[0];
constexpr uint32_t BLOOM_BOX_V281_PS = KFP::bloom_blur_pixel_shaders[1];
// dgVoodoo's fixed-function emulation shaders of the HUD and menus (2.87.6 only): textured sprites, font
// glyphs, constant colour. Never seen in a scene draw. Its clear-by-quad 0xE70DDBD9 is left out: any partial D3D9 Clear can take it.
constexpr uint32_t ui_pixel_shaders[] = {0x16DF9853, 0x286636D9, 0xA1D2337D};
static_assert(std::ranges::is_sorted(ui_pixel_shaders));

#if DEVELOPMENT
static bool g_mv_enable = false;       // Motion vectors without an upscaler
static bool g_mv_debug_view = false;   // Core's debug draw of the motion vector target
static bool g_mv_force_jitter = false; // The projection jitter without an upscaler
static bool g_sr_reactive_enable = true;
// The additive draws' reactivity, scaled and capped at 0.9 (item sparkles write up to ~0.14: under a threshold they smeared)
static float g_sr_reactive_scale = 2.f;
static float g_sr_reactive_threshold = 0.5f; // The alpha blended draws': under it 0, over it 0.9 (Mass Effect 2007's and Mirror's Edge's)
static bool g_sr_reactive_debug_view = false;
// Predication from the scene depth, and its plane-deviation tolerance ("Luma_KFP_DepthEdges.hlsl")
static bool g_smaa_predication = true;
static float g_smaa_pred_tolerance = 0.02f;
static bool g_msaa_coverage_enable = true; // The alpha tested materials' alpha to coverage (with the resolve, "g_msaa_resolve_enable")
#else
constexpr bool g_mv_enable = false;
constexpr bool g_mv_force_jitter = false;
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 2.f;
constexpr float g_sr_reactive_threshold = 0.5f;
constexpr bool g_smaa_predication = true;
constexpr float g_smaa_pred_tolerance = 0.02f;
constexpr bool g_msaa_coverage_enable = true;
#endif
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false;      // SMAA T2x: a two phase jitter and the previous frame, through the upscalers' motion vectors
static float g_rcas_sharpness = 0.f; // RCAS on the upscaler's or SMAA's output, 0 = off
// HDR-weighted MSAA resolve (Core's "DrawMSAAResolve()") on the fp16 mirror and alpha to coverage, with the game's MSAA on
static bool g_msaa_resolve_enable = true;
// The exe patches of "ExeFixes", read once at startup
static bool g_native_resolution = true;
static bool g_high_resolution_maps = true;
// Applied live by the game's main thread ("ExeFixes::FrameRate")
static bool g_unlock_frame_rate = true;
// SMAA's and T2x's resources and the reactive masks go after this many frames without their pass (MEM-11)
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

using SceneMotionVectors::PixelShaderPatch;
// The MSAA alpha to coverage: the game's patch after the unmatched blended draws' mask ("blended_mask_patch", GAME_0)
constexpr PixelShaderPatch COVERAGE_PATCH = PixelShaderPatch::GAME_1;

// A column vector view projection (the game's, one register per clip component) that projects (w depends on the position), not an
// orthographic transform (2D passes)
template <typename T>
static bool IsProjecting(const T* m)
{
   return std::abs(m[12]) + std::abs(m[13]) + std::abs(m[14]) >= T(0.5);
}

// The exe (no ASLR) has "code" at "address": its fixed addresses are read only on that build
static bool MatchesExeCode(uintptr_t address, std::span<const uint8_t> code)
{
   const auto* const image = reinterpret_cast<const IMAGE_DOS_HEADER*>(GetModuleHandleW(nullptr));
   if (reinterpret_cast<uintptr_t>(image) != 0x400000)
      return false;
   const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(image) + image->e_lfanew);
   return nt->OptionalHeader.SizeOfImage > address + code.size() - 0x400000 && std::memcmp(reinterpret_cast<const void*>(address), code.data(), code.size()) == 0;
}

// The game's brightness slider is a D3D9 SetGammaRamp, which dgVoodoo applies in its present blit (or forwards to the OS ramp),
// distorting HDR output. The hook keeps the ramp off dgVoodoo and hands its exponent to the display map ("GammaRampExponent").
// Kung Fu Panda's ramp (FUN_007a9e40) is a power curve plus a tinted black lift:
// ramp_c[i] = clamp(scale_c * pow(i / 255, e) + lift_c) with scale 1. Only the exponent is kept, the lift is dropped deliberately: windowed
// vanilla shows no ramp at all (= Panda.asi ColorCorrection 0), and the live default is linear with the full lift.
namespace GammaRamp
{
   constexpr size_t SET_GAMMA_RAMP_SLOT = 21; // IDirect3DDevice9 vtable
   using SetGammaRampFunc = void(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, const D3DGAMMARAMP*);
   static SetGammaRampFunc original = nullptr;
   static void** patched_slot = nullptr;
   static std::atomic<float> exponent = 1.f;

   // From the ramp's first and middle entries (16 bit): the middle one without the lift, clamped against odd ramps. Not normalized by the
   // default slider's exponent: live, the default slider (0.4) gives exponent 1, so it already means no change (the same look with or
   // without the ramp).
   static float ExponentOf(uint32_t black_entry, uint32_t middle_entry)
   {
      const float ramp_value = (std::max)((float(middle_entry) - float(black_entry)) / 65535.f, 1e-4f);
      return std::clamp(std::log(ramp_value) / std::log(128.f / 255.f), 0.25f, 4.f);
   }

   static void STDMETHODCALLTYPE HookSetGammaRamp(IDirect3DDevice9* device, UINT swap_chain, DWORD flags, const D3DGAMMARAMP* ramp)
   {
      if (ramp)
      {
         exponent = ExponentOf(ramp->red[0], ramp->red[128]);
      }
   }

   static void Install(IDirect3DDevice9* device)
   {
      void** const vtable = *reinterpret_cast<void***>(device);
      if (vtable[SET_GAMMA_RAMP_SLOT] == reinterpret_cast<void*>(&HookSetGammaRamp))
         return;
      // The ramp the game set before the hook; dgVoodoo's GetGammaRamp returns it divided by 257
      D3DGAMMARAMP ramp = {};
      device->GetGammaRamp(0, &ramp);
      exponent = ExponentOf(ramp.red[0] * 257u, ramp.red[128] * 257u);
      original = reinterpret_cast<SetGammaRampFunc>(vtable[SET_GAMMA_RAMP_SLOT]);
      // That ramp already reached dgVoodoo: back to identity
      D3DGAMMARAMP identity;
      for (WORD i = 0; i < 256; i++)
      {
         identity.red[i] = identity.green[i] = identity.blue[i] = WORD(i * 257);
      }
      original(device, 0, D3DSGR_NO_CALIBRATION, &identity);
      const void* const hook = reinterpret_cast<const void*>(&HookSetGammaRamp);
      System::PatchMemory(&vtable[SET_GAMMA_RAMP_SLOT], &hook, sizeof(hook), System::PatchMemoryType::Data);
      patched_slot = &vtable[SET_GAMMA_RAMP_SLOT];
   }

   static void Uninstall()
   {
      if (!patched_slot)
         return;
      System::PatchMemory(patched_slot, &original, sizeof(original), System::PatchMemoryType::Data);
      patched_slot = nullptr;
   }
} // namespace GammaRamp

// Panda.asi's resolution and map size patches, sized from the desktop instead of an ini. Applied at addon init, which runs inside
// the game's Direct3DCreate9: before FUN_0070eca0 lists the supported modes, FUN_0070ed80 picks one and any map is created.
// Game.exe 1.0.0.57 only: every site's vanilla bytes are checked first (COMP-EXE-1), and nothing is written on a mismatch (COMP-EXE-2).
namespace ExeFixes
{
   // The game's settings key (DAT_009f1048): FUN_00559970 creates "Software\<company>\<game>" in HKCU, FUN_005597b0 its "Settings"
   // subkey. FUN_0070ed80 reads ResolutionX/Y (DWORD) there and writes the picked mode back.
   constexpr const wchar_t* SETTINGS_KEY = L"Software\\Activision\\Kung Fu Panda\\Settings";
   // FUN_0070ed80: the saved and the default mode looked up through the supported list and the mode table
   constexpr uintptr_t MODE_LOOKUP_ADDRESS = 0x70EF63;
   constexpr uint8_t MODE_LOOKUP_CODE[] = {0x8B, 0x04, 0x8D, 0x00, 0x3D, 0xB4, 0x00, 0x3B, 0xC7, 0x74, 0x3E, 0xC1, 0xE0, 0x04, 0x8B, 0x90, 0x18, 0x3D, 0xA8, 0x00};
   // FUN_0070ed80: the picked entry copied to the resolution globals 0xBAD4BC..0xBAD4C8 (Panda.asi NOPs the 0x70F1A0/0x70F1A9 stores)
   constexpr uintptr_t MODE_COPY_ADDRESS = 0x70F18D;
   constexpr uint8_t MODE_COPY_CODE[] = {0x8B, 0x0C, 0x9D, 0x00, 0x3D, 0xB4, 0x00, 0x8B, 0xC1, 0xC1, 0xE0, 0x04, 0x05, 0x18, 0x3D, 0xA8, 0x00, 0x8B, 0x10, 0x89,
      0x15, 0xBC, 0xD4, 0xBA, 0x00, 0x8B, 0x50, 0x04, 0x89, 0x15, 0xC0, 0xD4, 0xBA, 0x00, 0x8B, 0x50, 0x08, 0x8B, 0x40, 0x0C, 0x89, 0x15, 0xC4, 0xD4, 0xBA, 0x00,
      0xA3, 0xC8, 0xD4, 0xBA, 0x00, 0x89, 0x0D, 0x6C, 0x66, 0xB4, 0x00};
   // FUN_00725f20 (the options' apply): the picked entry read from the mode table
   constexpr uintptr_t MODE_APPLY_ADDRESS = 0x725F6E;
   constexpr uint8_t MODE_APPLY_CODE[] = {0x05, 0x18, 0x3D, 0xA8, 0x00};
   // FUN_0080ff00 (Reset, level load): BnxZPassMap's "push height; push width". Its D24S8 is also the water targets' (384²) depth, so
   // neither side goes below 384.
   constexpr uintptr_t Z_MAP_ADDRESS = 0x80FF1D;
   constexpr uint8_t Z_MAP_CODE[] = {0x6A, 0x01, 0x6A, 0x00, 0x68, 0x80, 0x01, 0x00, 0x00, 0x68, 0x80, 0x01, 0x00, 0x00};
   constexpr uintptr_t Z_MAP_HEIGHT_IMMEDIATE = 0x80FF22;
   constexpr uintptr_t Z_MAP_WIDTH_IMMEDIATE = 0x80FF27;
   constexpr uint32_t Z_MAP_MIN_SIZE = 384;
   // FUN_00825da0: the shadow map's size (0xB462FC) compared, stored, then the square map created with it
   constexpr uintptr_t SHADOW_MAP_ADDRESS = 0x825DA0;
   constexpr uint8_t SHADOW_MAP_CODE[] = {0x81, 0x3D, 0xFC, 0x62, 0xB4, 0x00, 0x00, 0x04, 0x00, 0x00, 0xF3, 0x0F, 0x10, 0x44, 0x24, 0x04, 0xF3, 0x0F, 0x11, 0x05,
      0x00, 0x63, 0xB4, 0x00, 0x74, 0x6A, 0xA1, 0x04, 0x63, 0xB4, 0x00, 0x85, 0xC0, 0xC7, 0x05, 0xFC, 0x62, 0xB4, 0x00, 0x00, 0x04, 0x00, 0x00, 0x74, 0x14, 0x50,
      0xE8, 0x5D, 0x92, 0xD1, 0xFF, 0xA1, 0x04, 0x63, 0xB4, 0x00, 0x50, 0xE8, 0x52, 0xD6, 0x08, 0x00, 0x83, 0xC4, 0x04, 0x6A, 0x01, 0x6A, 0x00, 0x68, 0x00, 0x04,
      0x00, 0x00, 0x68, 0x00, 0x04, 0x00, 0x00, 0x6A, 0x72, 0x68, 0x40, 0x01, 0x00, 0x00};
   constexpr uintptr_t SHADOW_MAP_IMMEDIATES[] = {0x825DA6, 0x825DC7, 0x825DE6, 0x825DEB};
   // Panda.asi's FPS limiter jump (its default ini enables it)
   constexpr uintptr_t PANDA_FPS_JUMP_ADDRESS = 0x7AC03C;
   constexpr uint8_t PANDA_FPS_JUMP_CODE[] = {0xE9, 0x6B, 0x1B, 0x16, 0x00, 0x90};
   constexpr uint8_t PANDA_NOPS[] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};

   struct Mode
   {
      uint32_t width;
      uint32_t height;
      uint32_t flags;
      uint32_t unused;
   };
   // .data: [0] unused, 1..7 valid. Slot 7 is vanilla's largest, 1680x1050.
   Mode* const MODES = reinterpret_cast<Mode*>(0xA83D18);
   constexpr uint32_t NATIVE_MODE_INDEX = 7;
   // The 16:9 camera tuning (byte 0xBAD4C6, else FUN_007f74b0's 4:3 one); vanilla sets it on 1280x720 and 1680x1050
   constexpr uint32_t WIDESCREEN_FLAG = 0x10000;
   // FUN_0070eca0's supported mode indices, 0 terminated, and the picked index (0 until FUN_0070ed80 ran)
   uint32_t* const SUPPORTED_MODES = reinterpret_cast<uint32_t*>(0xB43D00);
   constexpr size_t SUPPORTED_MODES_COUNT = 7;
   const uint32_t* const SELECTED_MODE = reinterpret_cast<const uint32_t*>(0xB4666C);

   // The frame rate, capped by the game's main loop FUN_007abf90 at 32 Hz. Each iteration updates the world with
   // FUN_007abdd0 by a fixed 1/30 s step, skips the render when late (FUN_007a9dc0), else renders and waits to the iteration's start + 1/32
   // s (FUN_007a9d60, Sleep(1) polling). The engine scales by its step (dt everywhere, pow damping), so the unlock feeds the update the
   // previous iteration's real time (at most 1/30: identity at 30 fps, slower below it, FRF-TIME-4) and drops the wait: no cap of Luma's.
   // The step's global 0x941E98 stays: the HUD and FUN_007cc260's frames to seconds read it too, so only the update's read moves.
   namespace FrameRate
   {
      constexpr uintptr_t WAIT_ADDRESS = 0x7A9D60; // void __cdecl (int64 deadline)
      constexpr uint8_t WAIT_CODE[] = {0x83, 0xEC, 0x08, 0x53, 0x55, 0x56, 0x57, 0x8B, 0x3D, 0x4C, 0xE0, 0x90, 0x00};
      constexpr uintptr_t IS_ON_TIME_ADDRESS = 0x7A9DC0; // bool __cdecl (int64 late threshold): false skips the render
      constexpr uint8_t IS_ON_TIME_CODE[] = {0x83, 0xEC, 0x08, 0x56, 0x57, 0x8D, 0x44, 0x24, 0x08, 0x50, 0xFF, 0x15, 0x4C, 0xE0, 0x90, 0x00};
      // The mouse's axis from one DirectInput delta (FUN_00555ec0: -lY, lY, -lX, lX, lZ, -lZ): counts / 100, clamped to [0, 1], read
      // like a stick that the camera turns by axis * speed * step. A frame's delta shrinks with the frame time, so unlocked the turn speed
      // fell with the frame rate squared over the step's share: the delta is scaled to its 30 fps size.
      constexpr uintptr_t MOUSE_AXIS_ADDRESS = 0x555E90;
      constexpr uint8_t MOUSE_AXIS_CODE[] = {0x8B, 0x44, 0x24, 0x04, 0x85, 0xC0, 0x7D, 0x07, 0xD9, 0x05, 0x1C, 0x27, 0x94, 0x00, 0xC3, 0x83, 0xF8, 0x64};
      // The camera's angular spring (yaw/pitch follow of the camera modes FUN_00808b70, FUN_0080a170, FUN_00809b00, FUN_00804b00):
      // float __cdecl (target, current, k, c), its velocity at [esi], angles wrapped to [-pi, pi). One step per call, no step.
      constexpr uintptr_t ANGULAR_SPRING_ADDRESS = 0x7F8360;
      constexpr uint8_t ANGULAR_SPRING_CODE[] = {0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xC0, 0x83, 0xEC, 0x40, 0xD9, 0x45, 0x08};
      // FUN_0080a170 latches its pitch spring's damping once, from the first step it sees: step * 24 - 0.3 (0.5 at 30 fps; 0 at 80 fps,
      // negative above, the pitch then oscillating). Vanilla's value is set first, with the latch's guard bit.
      float* const PITCH_DAMPING = reinterpret_cast<float*>(0xBC9B5C);
      uint32_t* const PITCH_DAMPING_GUARD = reinterpret_cast<uint32_t*>(0xBC9B60);
      constexpr uintptr_t PITCH_DAMPING_LATCH_ADDRESS = 0x80A311; // "test [guard], 1" ... "movss [0xBC9B5C], xmm0"
      constexpr uint8_t PITCH_DAMPING_LATCH_CODE[] = {0xF6, 0x05, 0x60, 0x9B, 0xBC, 0x00, 0x01};
      constexpr float MAX_STEP = 1.f / 30.f;
      // FUN_00809f00's position spring per call: v += (target - x) * 0.02 - v * 2 * sqrt(0.02); x += v
      constexpr float POSITION_SPRING_K = 0.02f;
      constexpr float POSITION_SPRING_SQRT_K = 0.141421356f;

      // What the redirected reads below take in place of their per call constants, per update (h = step * 30, 1 at 30 fps; identity
      // there, FRF-TIME-4). Per call springs and lerps keep their form with h-scaled constants: a lerp k becomes 1 - (1 - k)^h; a spring's
      // per call velocity (x += v) has damping 1 - (1 - c)^h and stiffness k * h² (its velocity per 1/30 s is v / h).
      // ponytail: the stored velocity is per call, so a change of h between two frames scales it once; exact with a per 1/30 s velocity.
      struct Rates
      {
         float step;
         float half_step; // For the 1/60 per call timers: vanilla ran them at half speed
         float position_spring_k;
         float position_spring_c_scale; // Times the game's sqrt(0.02)
         float speed_lerp_k;
         float ground_lerp_k;
         float coast_decay;
         float ik_head_rate; // Times the update's step: 1 - (1 - 15 / 30)^h over the step
         float ik_spine_rate;
      };

      // The vanilla constants at step = MAX_STEP
      static Rates RatesFor(float step)
      {
         const float h = step / MAX_STEP;
         const float position_spring_c = 1.f - std::pow(1.f - 2.f * POSITION_SPRING_SQRT_K, h);
         return {
            .step = step,
            .half_step = step / 2.f,
            .position_spring_k = POSITION_SPRING_K * h * h,
            .position_spring_c_scale = position_spring_c / POSITION_SPRING_SQRT_K,
            .speed_lerp_k = 1.f - std::pow(1.f - 0.025f, h),
            .ground_lerp_k = 1.f - std::pow(1.f - 0.1f, h),
            .coast_decay = std::pow(0.95f, h),
            .ik_head_rate = (1.f - std::pow(1.f - 15.f * MAX_STEP, h)) / step,
            .ik_spine_rate = (1.f - std::pow(1.f - 24.f * MAX_STEP, h)) / step,
         };
      }
      static Rates rates = RatesFor(MAX_STEP);

      // An SSE "op xmm, [address]" whose 4 byte address operand (at +4) goes to one of "rates"
      struct ReadRedirect
      {
         uintptr_t instruction;
         std::array<uint8_t, 8> code;
         const float* value;
      };
      static const ReadRedirect read_redirects[] = {
         // FUN_007abdd0's step to the world update: 0x941E98 (1/30)
         {0x7ABE6E, {0xF3, 0x0F, 0x10, 0x05, 0x98, 0x1E, 0x94, 0x00}, &rates.step},
         // FUN_007ac880's three hit-stop / slow-motion timers (freeze, then a ramp): -= 0xBB9BB4 (1/60) per call
         {0x7AC8DC, {0xF3, 0x0F, 0x5C, 0x1D, 0xB4, 0x9B, 0xBB, 0x00}, &rates.half_step},
         {0x7AC8FB, {0xF3, 0x0F, 0x5C, 0x1D, 0xB4, 0x9B, 0xBB, 0x00}, &rates.half_step},
         {0x7AC91D, {0xF3, 0x0F, 0x5C, 0x1D, 0xB4, 0x9B, 0xBB, 0x00}, &rates.half_step},
         // FUN_008151c0's rumble envelope: += 0x9585C8 (1/60) per call
         {0x81528A, {0xF3, 0x0F, 0x58, 0x05, 0xC8, 0x85, 0x95, 0x00}, &rates.half_step},
         // FUN_0080b980's pickup magnet: collectibles move speed * 0xBB9BB4 (1/60) per call
         {0x80B9B3, {0xF3, 0x0F, 0x10, 0x05, 0xB4, 0x9B, 0xBB, 0x00}, &rates.half_step},
         // FUN_00858d20's fades that ignore the pause: 0xBB9BB4 (1/60) per call
         {0x858DE2, {0xF3, 0x0F, 0x10, 0x0D, 0xB4, 0x9B, 0xBB, 0x00}, &rates.half_step},
         // FUN_00809f00's position spring: k 0x94CC48 (0.02) and the 2 0x91572C that doubles sqrt(0.02) into the damping
         {0x809F46, {0xF3, 0x0F, 0x10, 0x1D, 0x48, 0xCC, 0x94, 0x00}, &rates.position_spring_k},
         {0x809F4E, {0xF3, 0x0F, 0x10, 0x2D, 0x2C, 0x57, 0x91, 0x00}, &rates.position_spring_c_scale},
         // FUN_0080a170's camera speed smoothing (+0x220): lerp by 0x958928 (0.025) per call
         {0x80A20F, {0xF3, 0x0F, 0x59, 0x05, 0x28, 0x89, 0x95, 0x00}, &rates.speed_lerp_k},
         // FUN_008da0e0 ("PonyHawk" vehicle, 4 wheels grounded): velocity lerped to the ground plane by 0x940718 (0.1) per call
         {0x8DB212, {0xF3, 0x0F, 0x10, 0x25, 0x18, 0x07, 0x94, 0x00}, &rates.ground_lerp_k},
         // FUN_00798ad0's inactive branch: +0x368/+0x36C *= 0x958678 (0.95) per call (the active one uses pow and the step)
         {0x798DBD, {0xF3, 0x0F, 0x10, 0x05, 0x78, 0x86, 0x95, 0x00}, &rates.coast_decay},
         // The IK controllers' easing (vtable 0x950668): x += (t - x) * step * 0xA85B48 (15) / 0x9585A8 (24), linear in the step. Their step
         // is the update's (the world's isn't time scaled), so the rate carries the exponential form's correction.
         {0x8E74CE, {0xF3, 0x0F, 0x59, 0x15, 0x48, 0x5B, 0xA8, 0x00}, &rates.ik_head_rate},
         {0x8E8B87, {0xF3, 0x0F, 0x59, 0x15, 0xA8, 0x85, 0x95, 0x00}, &rates.ik_spine_rate},
      };

      using WaitFunc = void(__cdecl*)(uint32_t deadline_low, int32_t deadline_high);
      using IsOnTimeFunc = uint32_t(__cdecl*)(uint32_t threshold_low, int32_t threshold_high);
      static MinHook::HookedFunction<WaitFunc> wait_hook;
      static MinHook::HookedFunction<IsOnTimeFunc> is_on_time_hook;
      static MinHook::HookedFunction<float(__cdecl*)(int32_t)> mouse_axis_hook;
      static MinHook::HookedFunction<void (*)()> angular_spring_hook;
      static void* angular_spring_original = nullptr; // "angular_spring_hook.original", for the thunk's asm
      static bool installed = false;

      // The game's main thread only (the loop's hooks)
      static bool reads_redirected = false;
      static int64_t frequency = 0;
      static int64_t last_exit = 0; // QPC of the previous wait's end: one loop iteration before the next update
      // uint32 for the MCP counters
      static uint32_t step_us = 0;
      static uint32_t clamped_steps = 0;

      static int64_t Now()
      {
         LARGE_INTEGER now;
         QueryPerformanceCounter(&now);
         return now.QuadPart;
      }

      // Before the next update runs them (FRF-HOOK-2: the thread that runs FUN_007abdd0)
      static void RedirectReads(bool redirect)
      {
         if (redirect == reads_redirected)
            return;
         for (const ReadRedirect& read : read_redirects)
         {
            const uint32_t original_address = uint32_t(read.code[4]) | (uint32_t(read.code[5]) << 8) | (uint32_t(read.code[6]) << 16) | (uint32_t(read.code[7]) << 24);
            const uint32_t address = (redirect ? uint32_t(reinterpret_cast<uintptr_t>(read.value)) : original_address);
            System::PatchMemory(reinterpret_cast<void*>(read.instruction + 4), &address, sizeof(address), System::PatchMemoryType::Code);
         }
         reads_redirected = redirect;
      }

      static float FramesPerUpdate()
      {
         return reads_redirected ? rates.step / MAX_STEP : 1.f;
      }

      // The game's wrap (x / 2pi + 0.5 - floor, - 0.5, * 2pi), with its constants
      static float WrapAngle(float angle)
      {
         const float inv_two_pi = *reinterpret_cast<const float*>(0x9586C8);
         const float two_pi = *reinterpret_cast<const float*>(0x95852C);
         const float turns = angle * inv_two_pi + 0.5f;
         return (turns - std::floor(turns) - 0.5f) * two_pi;
      }

      // FUN_007f8360 with the step: the velocity stays per 1/30 s (the game's unit), damped by (1 - c)^h, pushed by k * h, applied * h
      static float __cdecl AngularSpring(float target, float current, float k, float c, float* velocity)
      {
         const float h = FramesPerUpdate();
         *velocity = WrapAngle(*velocity * std::pow((std::max)(1.f - c, 0.f), h) + WrapAngle(target - current) * k * h);
         return WrapAngle(current + *velocity * h);
      }

      // Its velocity comes in esi; it clobbers only eax, ecx and edx (CRT floor calls), as a cdecl function does. Locked, the original runs.
      __declspec(naked) static void AngularSpringThunk()
      {
         __asm {
            cmp byte ptr reads_redirected, 0
            jne scaled
            jmp dword ptr angular_spring_original
         scaled:
            mov eax, esp
            push esi
            push dword ptr [eax + 16]
            push dword ptr [eax + 12]
            push dword ptr [eax + 8]
            push dword ptr [eax + 4]
            call AngularSpring
            add esp, 20
            ret
         }
      }

      static void __cdecl Wait(uint32_t deadline_low, int32_t deadline_high)
      {
         // Unlocked, no wait: the cap is the game's VSync or an external limiter's
         if (!g_unlock_frame_rate)
         {
            wait_hook.original(deadline_low, deadline_high);
         }
         // The next update's step: this iteration's time (the first one after a toggle or a load gets the cap)
         const int64_t now = Now();
         const float elapsed = (last_exit != 0 ? float(double(now - last_exit) / double(frequency)) : MAX_STEP);
         last_exit = now;
         const float step = std::clamp(elapsed, 1e-4f, MAX_STEP); // Never 0: "MouseAxis" divides by it
         rates = RatesFor(step);
         clamped_steps += (elapsed > MAX_STEP);
         step_us = uint32_t(step * 1'000'000.f);
         RedirectReads(g_unlock_frame_rate);
      }

      // Unlocked, a skipped render would only catch up a fixed step: the variable one already covers the time
      static uint32_t __cdecl IsOnTime(uint32_t threshold_low, int32_t threshold_high)
      {
         return g_unlock_frame_rate ? 1 : is_on_time_hook.original(threshold_low, threshold_high);
      }

      // Returned in ST0, as the original. The step is the time the delta accumulated over (both cover the previous loop iteration).
      static float __cdecl MouseAxis(int32_t counts)
      {
         return std::clamp(float(counts) / (FramesPerUpdate() * 100.f), 0.f, 1.f);
      }

      static void DetachHooks()
      {
         MinHook::Detach(&wait_hook);
         MinHook::Detach(&is_on_time_hook);
         MinHook::Detach(&mouse_axis_hook);
         MinHook::Detach(&angular_spring_hook);
      }

      static void Install()
      {
         const bool reads_match = std::all_of(std::begin(read_redirects), std::end(read_redirects), [](const ReadRedirect& read)
            { return MatchesExeCode(read.instruction, read.code); });
         if (!reads_match || !MatchesExeCode(WAIT_ADDRESS, WAIT_CODE) || !MatchesExeCode(IS_ON_TIME_ADDRESS, IS_ON_TIME_CODE) ||
             !MatchesExeCode(MOUSE_AXIS_ADDRESS, MOUSE_AXIS_CODE) || !MatchesExeCode(ANGULAR_SPRING_ADDRESS, ANGULAR_SPRING_CODE) ||
             !MatchesExeCode(PITCH_DAMPING_LATCH_ADDRESS, PITCH_DAMPING_LATCH_CODE))
            return;
         // Before the first camera frame (the addon loads inside Direct3DCreate9); vanilla's 30 fps value, so locked too
         if ((*PITCH_DAMPING_GUARD & 1) == 0)
         {
            *PITCH_DAMPING = 0.5f;
            *PITCH_DAMPING_GUARD |= 1;
         }
         LARGE_INTEGER qpc_frequency;
         QueryPerformanceFrequency(&qpc_frequency);
         frequency = qpc_frequency.QuadPart;
         installed = MinHook::Attach(&wait_hook, reinterpret_cast<void*>(WAIT_ADDRESS), &Wait) &&
                     MinHook::Attach(&is_on_time_hook, reinterpret_cast<void*>(IS_ON_TIME_ADDRESS), &IsOnTime) &&
                     MinHook::Attach(&mouse_axis_hook, reinterpret_cast<void*>(MOUSE_AXIS_ADDRESS), &MouseAxis) &&
                     MinHook::Attach(&angular_spring_hook, reinterpret_cast<void*>(ANGULAR_SPRING_ADDRESS), &AngularSpringThunk);
         if (!installed)
         {
            DetachHooks();
            return;
         }
         angular_spring_original = reinterpret_cast<void*>(angular_spring_hook.original);
      }

      // From "DLL_PROCESS_DETACH", on the loader thread (not FRF-HOOK-2's main thread): the redirected reads point into the addon's memory
      static void Uninstall()
      {
         if (!installed)
            return;
         DetachHooks();
         RedirectReads(false);
         installed = false;
      }
   } // namespace FrameRate

   static bool panda_asi = false;
   static bool exe_supported = false;
   // uint32 for the MCP counters
   static uint32_t native_width = 0;
   static uint32_t native_height = 0;
   static uint32_t resolution_patched = 0;
   static uint32_t maps_patched = 0;

   static void Apply()
   {
      // "OnInit" can run twice per load, and the second run would find the patched bytes (COMP-EXE-4)
      static bool applied = false;
      if (std::exchange(applied, true))
         return;
      reshade::get_config_value(nullptr, NAME, "NativeResolution", g_native_resolution);
      reshade::get_config_value(nullptr, NAME, "HighResolutionMaps", g_high_resolution_maps);
      reshade::get_config_value(nullptr, NAME, "UnlockFrameRate", g_unlock_frame_rate);

      // Panda.asi (loaded at process start by binkw32.dll's ASI loader) writes the same sites from its own ini
      panda_asi = GetModuleHandleW(L"Panda.asi") != nullptr || MatchesExeCode(PANDA_FPS_JUMP_ADDRESS, PANDA_FPS_JUMP_CODE) || MatchesExeCode(0x70F1A0, PANDA_NOPS);
      if (panda_asi)
         return;
      FrameRate::Install();
      constexpr Mode vanilla_native_mode = {.width = 1680, .height = 1050, .flags = WIDESCREEN_FLAG};
      exe_supported = MatchesExeCode(MODE_LOOKUP_ADDRESS, MODE_LOOKUP_CODE) &&
                      MatchesExeCode(MODE_COPY_ADDRESS, MODE_COPY_CODE) && MatchesExeCode(MODE_APPLY_ADDRESS, MODE_APPLY_CODE) &&
                      MatchesExeCode(Z_MAP_ADDRESS, Z_MAP_CODE) && MatchesExeCode(SHADOW_MAP_ADDRESS, SHADOW_MAP_CODE) &&
                      std::memcmp(&MODES[NATIVE_MODE_INDEX], &vanilla_native_mode, sizeof(Mode)) == 0;
      // The primary display's current mode in pixels: the game can run DPI unaware, where the screen metrics are scaled
      DEVMODEW display_mode = {.dmSize = sizeof(DEVMODEW)};
      if (!exe_supported || !EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &display_mode))
         return;
      native_width = display_mode.dmPelsWidth;
      native_height = display_mode.dmPelsHeight;

      const auto patch_immediate = [](uintptr_t address, uint32_t value)
      {
         System::PatchMemory(reinterpret_cast<void*>(address), &value, sizeof(value));
      };
      if (g_native_resolution && native_width >= 640 && native_height >= 480)
      {
         // Slot 7 becomes the native mode, unless the table already has it
         const bool listed = std::any_of(&MODES[1], &MODES[NATIVE_MODE_INDEX + 1], [](const Mode& mode)
            { return mode.width == native_width && mode.height == native_height; });
         if (!listed)
         {
            MODES[NATIVE_MODE_INDEX] = {.width = native_width, .height = native_height, .flags = ((native_width * 3 > native_height * 4) ? WIDESCREEN_FLAG : 0)};
         }
         // The default: FUN_0070ed80 takes its fallback from FUN_007245b0, which runs a copy of FUN_007244c0 in the protected "diabolus"
         // section (patching .text has no effect), so the saved mode is seeded instead. A saved choice (both values DWORD) is kept.
         const bool saved = RegGetValueW(HKEY_CURRENT_USER, SETTINGS_KEY, L"ResolutionX", RRF_RT_REG_DWORD, nullptr, nullptr, nullptr) == ERROR_SUCCESS &&
                            RegGetValueW(HKEY_CURRENT_USER, SETTINGS_KEY, L"ResolutionY", RRF_RT_REG_DWORD, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
         if (!saved)
         {
            RegSetKeyValueW(HKEY_CURRENT_USER, SETTINGS_KEY, L"ResolutionX", REG_DWORD, &native_width, sizeof(native_width));
            RegSetKeyValueW(HKEY_CURRENT_USER, SETTINGS_KEY, L"ResolutionY", REG_DWORD, &native_height, sizeof(native_height));
         }
         // The list was already built (the addon loaded after the game's first device): slot 7 goes in its first free entry
         uint32_t* const supported_end = SUPPORTED_MODES + SUPPORTED_MODES_COUNT;
         if (*SELECTED_MODE != 0 && std::find(SUPPORTED_MODES, supported_end, NATIVE_MODE_INDEX) == supported_end)
         {
            if (uint32_t* const free_entry = std::find(SUPPORTED_MODES, supported_end, 0u); free_entry != supported_end)
            {
               *free_entry = NATIVE_MODE_INDEX;
            }
         }
         resolution_patched = 1;
      }
      if (g_high_resolution_maps)
      {
         // Half the native size: a lower resolution picked in the options samples a larger map
         patch_immediate(Z_MAP_WIDTH_IMMEDIATE, (std::max)(Z_MAP_MIN_SIZE, (native_width + 1) / 2));
         patch_immediate(Z_MAP_HEIGHT_IMMEDIATE, (std::max)(Z_MAP_MIN_SIZE, (native_height + 1) / 2));
         const uint32_t shadow_map_size = (native_height <= 1440 ? 2048 : 4096);
         for (const uintptr_t address : SHADOW_MAP_IMMEDIATES)
         {
            patch_immediate(address, shadow_map_size);
         }
         maps_patched = 1;
      }
   }
} // namespace ExeFixes

// A replacement registered by name ("Name_0x########"): "Name" binds "hash" and, when dgVoodoo 2.81.3 translates it differently (ps_4_0),
// "Name_v281" binds "v281_hash" (one name keys one hash set, and the twin is its own source)
struct ShaderRedirect
{
   const char* name;
   uint32_t hash;
   uint32_t v281_hash = 0;
};

// Core creates it in "OnCreateDevice", and "MCP_GAME_TEXTURE" reads it unqualified
struct KungFuPandaGameDeviceData final : public GameDeviceData
{
   // The HDR display map ran this frame, before the UI ("DrawDisplayMap"). The present blit then doesn't map the frame again
   // ("KFP_Present.hlsl"). Immediate context only.
   bool display_mapped = false;
   // A material drew this frame: the fixed-function UI rule of "scene_over" stops. Immediate context only.
   bool scene_applied = false;
   // The last output sized post pass' target (the frame: the bloom composite, the ColorFilter composite, depth of field)
   com_ptr<ID3D11Resource> post_target;
   // The frame right after the display map (and a video drawn after it): the present blit bounds what drew later by it, as the vanilla
   // UNORM frame clamped those blends at 1 ("KFP_Present.hlsl"). "ui_bound_pending" is the frame of a video drawn after we
   // return, copied at the next immediate draw. Immediate context only. Also the copy "DrawDisplayMap" reads, before it's captured
   // (the map runs once per frame, before the capture).
   com_ptr<ID3D11Texture2D> ui_bound;
   com_ptr<ID3D11ShaderResourceView> ui_bound_srv;
   com_ptr<ID3D11Resource> ui_bound_pending;
   DXGI_FORMAT ui_bound_pending_format = DXGI_FORMAT_UNKNOWN;
   bool ui_bound_valid = false;

   // ---- DLAA / FSR / XeSS / Luma TAA with motion vectors and jitter from patched shaders (one per-draw buffer: dgVoodoo's vc4) ----
   // DLSS, FSR and XeSS run in the x64 helper of Core's SR bridge (the game is 32-bit, see "SRBridge.h"), Luma TAA in process.
   // An upscaler is picked and hasn't failed, latched at present for the whole frame
   bool sr_active = false;
   // The upscaler's output goes back into the scene without its alpha, drawn from this view of it
   com_ptr<ID3D11BlendState> sr_rgb_blend_state;
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;
   // The upscalers' input: the scene decoded to linear ("Luma_KFP_SRGamma.hlsl"), RCAS' output afterwards; and the scene's view for it
   TextureViews sr_input;
   com_ptr<ID3D11Resource> sr_scene;
   com_ptr<ID3D11ShaderResourceView> sr_scene_srv;

   // The scene tracking this frame ("mv.active": an upscaler, T2x, the DEV toggle or SMAA at the scene's end, set at present) and its
   // state machine (Core's)
   SceneMotionVectors::State mv;
   // The scene's draws take motion vectors and jitter this frame (an upscaler, T2x or the DEV toggle, set at present). Without them
   // (SMAA 1x) the scene only opens and ends, its color, depth and frame camera taken for SMAA and its predication.
   bool mv_draws = false;
   // The upscaler drew the last frame: only then the scene jitters (frames it skips would reach the screen jittered)
   bool mv_jitter_allowed = false;
   float sr_vert_fov = 1.0471976f; // FSR's vertical FOV (radians): the last camera's, 60 degrees until one is seen
   // The upscalers' near and far: the last camera's with a usable projection, Core's defaults until one is seen
   float sr_near_plane = SR::SuperResolutionImpl::DrawData{}.near_plane;
   float sr_far_plane = SR::SuperResolutionImpl::DrawData{}.far_plane;
   // The scene depth (D24S8, dgVoodoo's INTZ texture) and the fill's view of it, kept while the scene depth is the same resource
   com_ptr<ID3D11Resource> scene_depth;
   com_ptr<ID3D11ShaderResourceView> scene_depth_srv;
   bool scene_depth_multisampled = false; // The game's MSAA depth: "scene_depth_srv" is a Texture2DMS view (sample 0 for SMAA's predication)
   // The game's MSAA is on (its scene resolved): the upscalers and SMAA T2x can't run (shown in the settings). "msaa_resolved" this
   // frame, "msaa_active" the last one (the coverage draws come before this frame's resolves). Immediate context only.
   bool msaa_resolved = false;
   bool msaa_active = false;
   // This frame's scene color: the material apply's target (see "apply_pixel_shaders"), null until its first draw. Only draws into it
   // take motion vectors; the others are only jittered.
   com_ptr<ID3D11Resource> scene_target;
   // The depth view "OpenScene" refused (not output sized), reset at present
   ID3D11DepthStencilView* open_refused_dsv = nullptr;
   // This scene's last frame camera candidate until one is taken ("TakeFrameCamera"): a view projection and the draw's camera rows it
   // came from
   struct FrameCameraCandidate
   {
      Math::Matrix44D view_projection;
      std::array<float, 16> source = {};
   };
   std::optional<FrameCameraCandidate> frame_camera_candidate;
   // SMAA predication's linearization of the scene depth: 1 / the projection's A and its near, from the last frame camera (0: none
   // seen, plain ULTRA)
   float pred_depth_scale = 0.f;
   float pred_near_plane = 0.f;

   // ---- Luma SMAA (see "RunSMAA") ----
   // The upscaler or Luma's SMAA antialiased this frame (Kung Fu Panda has no AA pass of its own, MSAA aside)
   bool aa_drawn = false;
#if DEVELOPMENT
   // The MCP counters ("aa.*"): this frame's, and the last complete frame's
   struct AAStats
   {
      uint32_t smaa_slot_b = 0; // SMAA at the scene's end
      uint32_t t2x_resolves = 0;
      uint32_t t2x_active = 0;
      uint32_t msaa_resolves = 0; // Resolves drawn by "DrawMSAAResolve()"
      uint32_t msaa_coverage = 0; // Draws swapped to their alpha to coverage pixel shader
      uint32_t smaa_msaa = 0;     // SMAA on the resolved scene
   };
   AAStats aa_stats;
   AAStats last_aa_stats;
#endif
   // SMAA metrics CB (b1), predication edge-ness and its CB, written every SMAA frame
   com_ptr<ID3D11Buffer> cb_smaa_metrics;
   com_ptr<ID3D11Buffer> cb_pred;
   com_ptr<ID3D11Texture2D> tex_pred;
   com_ptr<ID3D11UnorderedAccessView> uav_pred;
   com_ptr<ID3D11ShaderResourceView> srv_pred;
   // SMAA's output (fp16, encoded as its input), and RCAS' input when it runs after SMAA
   com_ptr<ID3D11Texture2D> tex_smaa_out;
   com_ptr<ID3D11RenderTargetView> tex_smaa_out_rtv;
   com_ptr<ID3D11ShaderResourceView> tex_smaa_out_srv;
   com_ptr<ID3D11Texture2D> tex_rcas_in;
   com_ptr<ID3D11RenderTargetView> tex_rcas_in_rtv;
   com_ptr<ID3D11ShaderResourceView> tex_rcas_in_srv;
   // The scene's copy SMAA reads at the scene's end (it writes the scene)
   com_ptr<ID3D11Texture2D> tex_snapshot;
   com_ptr<ID3D11ShaderResourceView> srv_snapshot;
   uint32_t smaa_frame = 0; // The last frame SMAA ran, for "IDLE_RELEASE_FRAMES"

   // SMAA T2x, set at present for the whole frame like "sr_active". The scene jitters only after a frame the resolve ran. The phase is
   // chosen when the scene opens, -1 if it didn't jitter.
   bool t2x_active = false;
   int t2x_phase = -1;
   bool mv_filled = false; // The fill wrote this frame's motion vectors (reset at present)
   SMAAT2xFrames t2x_frames;

   // The upscaler's input and our view of Core's output ("sr_output_color"), recreated at the next upscale
   void ReleaseSRInputs()
   {
      sr_output_srv.reset();
      sr_input = {};
   }

   // SMAA's own resources, apart from Core's ("ReleaseSMAAIntermediates"); recreated at their next use
   void ReleaseSMAAScratch()
   {
      tex_pred.reset();
      uav_pred.reset();
      srv_pred.reset();
      tex_smaa_out.reset();
      tex_smaa_out_rtv.reset();
      tex_smaa_out_srv.reset();
      tex_rcas_in.reset();
      tex_rcas_in_rtv.reset();
      tex_rcas_in_srv.reset();
      tex_snapshot.reset();
      srv_snapshot.reset();
   }
};

static KungFuPandaGameDeviceData& GetGameDeviceData(DeviceData& device_data)
{
   return *static_cast<KungFuPandaGameDeviceData*>(device_data.game);
}

static const KungFuPandaGameDeviceData& GetGameDeviceData(const DeviceData& device_data)
{
   return *static_cast<const KungFuPandaGameDeviceData*>(device_data.game);
}

// The whole mod. No game display pass, so the HDR display map runs where the scene ends, before what draws over it ("scene_over",
// "DrawDisplayMapOverScene"), else in dgVoodoo's present blit ("KFP_Present.hlsl"), which also bounds what drew after the map
// ("ui_bound"). The brightness slider is a D3D9 gamma ramp ("GammaRamp").
class KungFuPanda final : public Game
{
   // The game's motion vector state for Core's buffer and bind events, null before the device data exists
   static SceneMotionVectors::State* GetSceneMotionVectors(reshade::api::device* device)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      return ((device_data && device_data->game) ? &GetGameDeviceData(*device_data).mv : nullptr);
   }

   // A texture's description, zeroed if it isn't a Texture2D (or null)
   static D3D11_TEXTURE2D_DESC GetTexture2DDesc(ID3D11Resource* resource)
   {
      D3D11_TEXTURE2D_DESC desc = {};
      com_ptr<ID3D11Texture2D> texture;
      if (resource && SUCCEEDED(resource->QueryInterface(&texture)))
      {
         texture->GetDesc(&desc);
      }
      return desc;
   }

   // The first writes of each mirrored target ("DllMain")
   static void AutoUpgradeWriters(std::initializer_list<std::span<const uint32_t>> writers)
   {
      for (const std::span<const uint32_t> hashes : writers)
      {
         for (const uint32_t hash : hashes)
         {
            auto_texture_format_upgrade_shader_hashes[hash] = {.rtv_slots = {0}};
         }
      }
   }

   // The replacements that compile and bind ("Name_0x########" files, "DllMain")
   static void RedirectShaders(std::span<const ShaderRedirect> redirects)
   {
      for (const ShaderRedirect& shader : redirects)
      {
         redirected_shader_hashes[shader.name] = {Shader::Hash_NumToStr(shader.hash)};
         if (shader.v281_hash != 0)
         {
            redirected_shader_hashes[std::string(shader.name) + "_v281"] = {Shader::Hash_NumToStr(shader.v281_hash)};
         }
      }
   }

   // The frame camera's view projection in its vc4 layout (column vectors, derived from the scene's draws, see "TakeFrameCamera")
   static constexpr size_t VIEW_PROJECTION_OFFSET = KFP::MotionVectorPatches::frame_camera.row * 16;

   // The upscalers that read the reactive mask the alpha blended draws write: FSR and Luma TAA (DLSS's current presets ignore it,
   // DLSS-Best-Practices TRN-2)
   static bool ReactiveMaskUsed(const DeviceData& device_data)
   {
      return g_sr_reactive_enable && GetGameDeviceData(device_data).sr_active && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
   }

   // What "SceneMotionVectors" (and "OpenScene") asks of the game. "Self" (CRTP) adds its rows ("layout", "cameras", "tie_break_rows",
   // "frame_camera") and "log_tag".
   template <typename Self>
   struct MotionVectorGameBase
   {
      static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)] = {"MV PS", "MV PS (mask)", "MV PS (mask)", "MV PS (blended)", "MV PS (blended, mask)", "Coverage PS", "", ""};
      // The unmatched alpha blended draws (particles rewritten every frame never match their previous selves): their motion is unknown,
      // they write the reactive mask (FSR-Best-Practices FMSK-7, MGRR's and Vanquish's).
      static constexpr PixelShaderPatch blended_mask_patch = PixelShaderPatch::GAME_0;

      // The scene: the fp16 mirror of the game's RGBA8 target, or the target itself where it isn't upgraded; single sample, with a
      // shader resource view (the upscaler reads it). The caller only lets the material apply's target through.
      static bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& rtv_desc, const D3D11_TEXTURE2D_DESC& color_desc)
      {
         const bool format = rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || rtv_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || rtv_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
         return format && color_desc.SampleDesc.Count == 1 && (color_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
      }

      // The main view's camera projects
      static bool AcceptFrameCamera(const std::vector<uint8_t>& constants)
      {
         static_assert(Self::frame_camera.row * 16 == VIEW_PROJECTION_OFFSET);
         const Math::Matrix44D view_projection = SceneMotionVectors::ReadMatrix(constants, VIEW_PROJECTION_OFFSET);
         return IsProjecting(view_projection.GetData());
      }

      static bool ReactiveMaskUsed(const DeviceData& device_data)
      {
         return KungFuPanda::ReactiveMaskUsed(device_data);
      }

      static bool MaskUnmatchedBlended(DeviceData& device_data)
      {
         return ReactiveMaskUsed(device_data);
      }

      static bool CanFill(DeviceData& device_data)
      {
         return GetGameDeviceData(device_data).scene_depth_srv && HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("KFP Motion Vector Fill CS"));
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
            return MotionVectorPatch::PatchPixelShader(code, code_size, Self::layout, error, /* targets_only */ true);
         case PixelShaderPatch::MASK_ALPHA:
         case PixelShaderPatch::MASK_ADDITIVE:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, Self::layout, SceneMotionVectors::reactive_slot,
               (patch == PixelShaderPatch::MASK_ADDITIVE ? MotionVectorPatch::ReactiveMode::ADDITIVE : MotionVectorPatch::ReactiveMode::ALPHA), error);
         case PixelShaderPatch::BLENDED:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, Self::layout, UINT32_MAX, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         case blended_mask_patch:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, Self::layout, SceneMotionVectors::reactive_slot, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         case COVERAGE_PATCH:
            // Offline: 186 alpha tests patched on each build, none inward only
            return CoveragePatch::PatchPixelShader(code, code_size, error);
         }
         return {};
      }
   };

   // The scene depth, from the scene's open or, without motion vectors, the material apply. The fill and SMAA's predication read it
   // through their own view, kept while it is the same resource;
   // the predication linearizes it with the frame camera's projection ("view_projection", null if not known yet).
   static void TrackSceneDepth(ID3D11Device* native_device, KungFuPandaGameDeviceData* gd, ID3D11Resource* depth, const float* view_projection)
   {
      if (depth != gd->scene_depth.get())
      {
         gd->scene_depth = depth;
         gd->scene_depth_srv.reset();
         // With the game's MSAA, the multisampled depth ("OnCreateResource" adds its shader resource bind)
         gd->scene_depth_multisampled = GetTexture2DDesc(depth).SampleDesc.Count > 1;
         const D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = CD3D11_SHADER_RESOURCE_VIEW_DESC((gd->scene_depth_multisampled ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D), DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
         native_device->CreateShaderResourceView(depth, &srv_desc, &gd->scene_depth_srv);
      }
      // An orthographic transform left current would give a meaningless A
      if (!view_projection || !IsProjecting(view_projection))
         return;
      const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(view_projection, /* row_vectors */ false);
      if (camera.depth_a > 0.0 && camera.near_plane > 0.0)
      {
         gd->pred_depth_scale = float(1.0 / camera.depth_a);
         gd->pred_near_plane = float(camera.near_plane);
      }
   }

   // SMAA ULTRA, 1x or T2x, then RCAS, of "source_srv" into "tex_smaa_out" (predication CS -> DrawSMAA -> T2x resolve -> RCAS).
   // "source_srv" (the scene, gamma 2.2 encoded) isn't written; the output is encoded the same way. The caller caches and restores the
   // state. False if it didn't draw.
   static bool RunSMAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11ShaderResourceView* source_srv)
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint2 size = GetViewTextureSize(source_srv);
      if (size.x == 0 || size.y == 0)
         return false;

      // "DrawSMAA" looks its passes up with ".at()": a shader reload must not release them mid-chain (seen in Sunset Overdrive)
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      // All or nothing: skip SMAA this frame while any pass is missing (async load, live reload)
      if (!copy_vs || !HasSMAAShaders(device_data))
         return false;
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      gd.smaa_frame = frame_index;

      const auto create_target = [&](com_ptr<ID3D11Texture2D>* texture, com_ptr<ID3D11RenderTargetView>* rtv, com_ptr<ID3D11ShaderResourceView>* srv)
      {
         if (*srv && GetViewTextureSize(srv->get()) == size)
            return true;
         texture->reset();
         rtv->reset();
         srv->reset();
         const D3D11_TEXTURE2D_DESC desc = CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R16G16B16A16_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
         if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &(*texture))) || FAILED(native_device->CreateRenderTargetView(texture->get(), nullptr, &(*rtv))) ||
             FAILED(native_device->CreateShaderResourceView(texture->get(), nullptr, &(*srv))))
         {
            texture->reset();
            rtv->reset();
            srv->reset();
            return false;
         }
         return true;
      };
      if (!create_target(std::addressof(gd.tex_smaa_out), std::addressof(gd.tex_smaa_out_rtv), std::addressof(gd.tex_smaa_out_srv)))
         return false;
      const bool sharpen = g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data) && create_target(std::addressof(gd.tex_rcas_in), std::addressof(gd.tex_rcas_in_rtv), std::addressof(gd.tex_rcas_in_srv));

      // The depth and the motion vectors may be bound as targets (an SRV of a bound target reads as null)
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);

      // Predication from the scene depth, which maps 1:1 only at the same size. Plain ULTRA when any input is missing (never scale 2.0
      // with a null texture)
      auto* const pred_cs = FindShader(device_data.native_compute_shaders, (gd.scene_depth_multisampled ? CompileTimeStringHash("KFP Depth Edges MS CS") : CompileTimeStringHash("KFP Depth Edges CS")));
      bool predication_ready = g_smaa_predication && pred_cs && gd.scene_depth_srv && gd.pred_depth_scale > 0.f && GetViewTextureSize(gd.scene_depth_srv.get()) == size;
      if (predication_ready)
      {
         const CB::DepthEdgesConstants constants = {.tolerance = g_smaa_pred_tolerance, .depth_scale = gd.pred_depth_scale, .near_plane = gd.pred_near_plane};
         predication_ready = PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_pred), &constants, sizeof(constants));
         if (!gd.srv_pred || GetViewTextureSize(gd.srv_pred.get()) != size)
         {
            gd.tex_pred.reset();
            gd.uav_pred.reset();
            gd.srv_pred.reset();
            // Edge-ness in [0,1] (saturated), only tested against SMAA_PREDICATION_THRESHOLD 0.5: 8 bits keep that test
            const D3D11_TEXTURE2D_DESC desc = CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R8_UNORM, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
            if (SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &gd.tex_pred)))
            {
               native_device->CreateUnorderedAccessView(gd.tex_pred.get(), nullptr, &gd.uav_pred);
               native_device->CreateShaderResourceView(gd.tex_pred.get(), nullptr, &gd.srv_pred);
            }
         }
         predication_ready = predication_ready && gd.uav_pred && gd.srv_pred;
      }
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

      // SMAA T2x: SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the output. It
      // needs this frame's motion vectors from the fill, at the frame's size. Without them this frame is 1x and the next one doesn't
      // jitter.
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("KFP SMAA T2x Blending Weight Calculation PS"));
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("KFP SMAA T2x Neighborhood Blending PS"));
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("KFP SMAA T2x Resolve PS"));
      bool t2x = gd.t2x_active && gd.mv_filled && gd.mv.srv && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps && GetViewTextureSize(gd.mv.srv.get()) == size;
      bool t2x_history = gd.t2x_frames.HasHistory(frame_index);
      if (t2x)
      {
         t2x = gd.t2x_frames.Ensure(native_device, size, &t2x_history);
      }

      // b1: the metrics, the predication threshold scale and T2x's subsample indices for the jitter phase (see "OpenScene"), 0 for 1x
      const float subsample_indices = SMAAT2xFrames::SubsampleIndices(t2x ? gd.t2x_phase : -1);
      const CB::SmaaMetrics metrics = {
         .rt_metrics = {1.f / float(size.x), 1.f / float(size.y), float(size.x), float(size.y)},
         .predication = {(predication_ready ? 2.f : 1.f), 0.f, 0.f, 0.f},
         .subsample_indices = {subsample_indices, subsample_indices, subsample_indices, 0.f},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.cb_smaa_metrics), &metrics, sizeof(metrics)))
         return false;
      // Metrics at VS+PS b1, bound here rather than through "DrawSMAA()" (which restores the slot): the T2x resolve reads them too
      ID3D11Buffer* const metrics_cb = gd.cb_smaa_metrics.get();
      native_device_context->VSSetConstantBuffers(1, 1, &metrics_cb);
      native_device_context->PSSetConstantBuffers(1, 1, &metrics_cb);

      ID3D11RenderTargetView* const output_rtv = (sharpen ? gd.tex_rcas_in_rtv.get() : gd.tex_smaa_out_rtv.get());
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = gd.mv.srv.get()};
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames.rtvs[frame_index & 1].get() : output_rtv), source_srv /* neighborhood blend (decoded) */,
         source_srv /* edge detection (encoded) */, (predication_ready ? gd.srv_pred.get() : nullptr), nullptr /* metrics, bound above */, (t2x ? &t2x_passes : nullptr));

      if (t2x)
      {
         gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, gd.mv.srv.get(), output_rtv, size, device_data.default_blend_state.get(), t2x_history, frame_index);
         ID3D11ShaderResourceView* const null_srvs[3] = {};
         native_device_context->PSSetShaderResources(0, 3, null_srvs);
#if DEVELOPMENT
         gd.aa_stats.t2x_resolves++;
#endif
      }

      if (sharpen)
      {
         DrawRCAS(native_device_context, device_data, gd.tex_rcas_in_srv.get(), gd.tex_smaa_out_rtv.get(), g_rcas_sharpness);
      }
      return true;
   }

   // Opens the scene at the frame's first mesh draw into output sized depth (the Z pass, shadows and reflections have their own): takes
   // the scene depth, rolls the last frame's camera and objects over and picks the jitter the whole scene draws
   // with. Once per present. "G": the game's "MotionVectorGame" traits.
   template <typename G>
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash, ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      com_ptr<ID3D11Resource> depth;
      dsv->GetResource(&depth);
      const D3D11_TEXTURE2D_DESC depth_desc = GetTexture2DDesc(depth.get());
      const uint2 depth_size = {depth_desc.Width, depth_desc.Height};
      if (depth_desc.SampleDesc.Count != 1 || depth_desc.Format != DXGI_FORMAT_R24G8_TYPELESS || depth_size.x != uint32_t(device_data.output_resolution.x) || depth_size.y != uint32_t(device_data.output_resolution.y))
      {
         gd.open_refused_dsv = dsv;
         return;
      }
      UINT viewport_count = 1;
      D3D11_VIEWPORT viewport = {};
      native_device_context->RSGetViewports(&viewport_count, &viewport);
      if (viewport_count == 0 || viewport.Width != float(depth_size.x) || viewport.Height != float(depth_size.y) || !SceneMotionVectors::GetPatchedVertexShader<G>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash).shader)
         return;
      // The projection comes with the frame camera ("TakeFrameCamera")
      TrackSceneDepth(native_device, &gd, depth.get(), nullptr);
      // Halton (2, 3) over the upscaler's phase count; pixels to NDC (y up). None until the upscaler is ready (the bridge's helper
      // starting shows the scene as it is).
      const SR::InstanceData* sr_instance_data = (gd.sr_active ? device_data.GetSRInstanceData() : nullptr);
      if (sr_instance_data && !sr_implementations[device_data.sr_type]->IsReady(sr_instance_data))
      {
         sr_instance_data = nullptr;
      }
      std::array<float, 2> jitter = (((sr_instance_data && gd.mv_jitter_allowed) || g_mv_force_jitter) ? GetSRJitter(device_data, sr_instance_data) : std::array<float, 2>{});
      // SMAA T2x: the sample offsets (0.25, 0.25) then (-0.25, -0.25) in y down pixels, for "SMAA.hlsl"'s T2x subsample indices 1 and
      // 2 (Mirror's Edge's). Only after a frame the resolve ran.
      gd.t2x_phase = gd.t2x_frames.Phase(gd.t2x_active, cb_luma_global_settings.FrameIndex);
      if (gd.t2x_phase >= 0)
      {
         const float shift = SMAAT2xFrames::JitterShift(gd.t2x_phase);
         jitter = {shift, shift};
      }
      if (!SceneMotionVectors::BeginFrame(&gd.mv, native_device, native_device_context, dsv, depth_size, jitter))
      {
         gd.t2x_phase = -1;
         return;
      }
      gd.frame_camera_candidate.reset();
   }

   // The frame camera (see "KFP::MotionVectorPatches::frame_camera"), from the scene's draws until one is taken, before "vertex_shader"'s
   // draw: a skinned draw's view projection, or another's product times the inverse of its tie-break transform (its world). A tie-break
   // row that isn't the world (material constants), the worldView + proj shaders and the odd skinned worldViewProj give other matrices,
   // so a candidate counts only once a draw with other camera rows gives the same one.
   template <typename G>
   static void TakeFrameCamera(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, KungFuPandaGameDeviceData* gd, const SceneMotionVectors::PatchedShader<ID3D11VertexShader>& vertex_shader)
   {
      namespace MVP = KFP::MotionVectorPatches;
      if (gd->mv.camera || !vertex_shader.shader || vertex_shader.camera_offset == 0)
         return;
      const bool skinned = vertex_shader.camera_offset == MVP::skinned_view_projection_row * 16 || vertex_shader.camera_offset == MVP::skinned_view_projection_after_row * 16;
      // A relatively indexed tie-break (bones, instance arrays) isn't a world
      if (!skinned && (vertex_shader.translation_offset == 0 || vertex_shader.translation_offset == MVP::object_row_offset * 16))
         return;
      ID3D11Buffer* const buffer = gd->mv.bound_states.ObjectBuffer(native_device_context);
      if (!buffer)
         return;
      const auto* const constants = gd->mv.constants.Latest(gd->mv.constants.Register(buffer));
      if (!constants || constants->size() < (std::max)(vertex_shader.camera_end, vertex_shader.translation_offset + UINT(sizeof(PatchedDraws::ObjectTransform))))
         return;
      KungFuPandaGameDeviceData::FrameCameraCandidate candidate = {.view_projection = SceneMotionVectors::ReadMatrix(*constants, vertex_shader.camera_offset)};
      std::memcpy(candidate.source.data(), constants->data() + vertex_shader.camera_offset, sizeof(candidate.source));
      if (!skinned)
      {
         Math::Matrix44D world = SceneMotionVectors::ReadAffineMatrix(*constants, vertex_shader.translation_offset);
         world.Invert();
         candidate.view_projection = candidate.view_projection * world;
      }
      if (!IsProjecting(candidate.view_projection.GetData()))
         return;
      // The same within the float precision of the game's products and their inversion (NaN from a singular "world" never agrees)
      const auto agrees = [&](const KungFuPandaGameDeviceData::FrameCameraCandidate& other)
      {
         for (int i = 0; i < 16; i++)
         {
            const double a = candidate.view_projection.GetData()[i];
            const double b = other.view_projection.GetData()[i];
            if (!(std::abs(a - b) <= 1e-3 * (std::max)({1.0, std::abs(a), std::abs(b)})))
               return false;
         }
         return true;
      };
      if (!gd->frame_camera_candidate || gd->frame_camera_candidate->source == candidate.source || !agrees(*gd->frame_camera_candidate))
      {
         gd->frame_camera_candidate = candidate;
         return;
      }
      auto camera = std::make_shared<std::vector<uint8_t>>(VIEW_PROJECTION_OFFSET + SceneMotionVectors::CAMERA_SIZE);
      SceneMotionVectors::WriteMatrix(camera.get(), VIEW_PROJECTION_OFFSET, candidate.view_projection);
      if (SceneMotionVectors::SetFrameCamera<G>(&gd->mv, camera))
      {
         TrackSceneDepth(native_device, gd, gd->scene_depth.get(), reinterpret_cast<const float*>(camera->data() + VIEW_PROJECTION_OFFSET));
      }
   }

   // SMAA's predication without a scene opened (no motion vectors, e.g. with the game's MSAA): the scene depth at the material apply's
   // first draw ("scene_target" then marks it done for the frame). "apply_draw": an immediate game draw of a material apply shader.
   static void TrackSceneDepthWithoutScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool apply_draw)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!apply_draw || !g_smaa_enable || gd.sr_active || gd.mv.scene_open || gd.scene_target)
         return;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(1, &rtv, &dsv);
      // Output sized only: a few writers also draw the 1024x1024 shadow map and the 384x384 views before the scene
      if (!rtv || !dsv || GetViewTextureSize(rtv.get()).x != uint32_t(device_data.output_resolution.x) || GetViewTextureSize(rtv.get()).y != uint32_t(device_data.output_resolution.y))
         return;
      rtv->GetResource(&gd.scene_target);
      com_ptr<ID3D11Resource> depth;
      dsv->GetResource(&depth);
      TrackSceneDepth(native_device, &gd, depth.get(), nullptr);
   }

   // DLAA/FSR/XeSS/Luma TAA: the scene's draws with motion vectors or jitter (see "DrawWithMotionVectors"), and the fill and upscaler at
   // "scene_end", the game's first pass after the scene (no scene opens on it). "apply": a material apply shader, whose target is the
   // scene. Then every draw without a patched shader gets the game's own back, if the last patched draw's are still bound. True if the
   // draw was drawn again (patched).
   template <typename G>
   static bool DrawSceneMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data,
      reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, std::function<void()>* original_draw_dispatch_func, bool is_immediate,
      bool game_draw, bool scene_end, bool apply, uint32_t pixel_shader_hash)
   {
      if (!is_immediate)
         return false;
      auto& gd = GetGameDeviceData(device_data);
      if (gd.mv.active)
      {
         // With a vertex shader, which the patched shaders can redo
         const bool game_mesh_draw = game_draw && (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex;
         if (scene_end)
         {
            if (gd.mv.scene_open)
            {
#if DEVELOPMENT
               gd.mv.stats.ended_by = pixel_shader_hash;
#endif
               EndScene(native_device, native_device_context, device_data);
            }
         }
         // Until the scene opens only the depth view matters (the Z pass, the shadow map and the reflections come first)
         else if (!gd.mv.scene_done && !gd.mv.scene_open && game_mesh_draw)
         {
            com_ptr<ID3D11DepthStencilView> scene_dsv;
            native_device_context->OMGetRenderTargets(0, nullptr, &scene_dsv);
            if (scene_dsv && scene_dsv.get() != gd.open_refused_dsv)
            {
               OpenScene<G>(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0], scene_dsv.get());
            }
         }
         // The game's MSAA: no scene opens (its depth is multisampled), but SMAA's predication still needs the frame camera's projection,
         // from the scene target's draws ("TrackSceneDepthWithoutScene" took the target and the depth), taken again each frame ("OnPresent"
         // resets it)
         if (gd.msaa_active && !gd.mv.scene_open && !gd.mv.camera && game_mesh_draw && gd.scene_target && gd.scene_depth_multisampled)
         {
            com_ptr<ID3D11RenderTargetView> rtv;
            native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
            com_ptr<ID3D11Resource> target;
            if (rtv)
            {
               rtv->GetResource(&target);
            }
            if (target == gd.scene_target)
            {
               TakeFrameCamera<G>(native_device, native_device_context, &gd, SceneMotionVectors::GetPatchedVertexShader<G>(&gd.mv, native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]));
            }
         }
         if (gd.mv.scene_open && game_mesh_draw)
         {
            const auto& vertex_shader = SceneMotionVectors::GetPatchedVertexShader<G>(&gd.mv, native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]);
            com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            com_ptr<ID3D11DepthStencilView> dsv;
            native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
            com_ptr<ID3D11Resource> target;
            if (rtvs[0])
            {
               rtvs[0]->GetResource(&target);
            }
            if (!gd.scene_target && target && apply)
            {
               gd.scene_target = target;
            }
            if (target && target == gd.scene_target)
            {
               TakeFrameCamera<G>(native_device, native_device_context, &gd, vertex_shader);
               // SMAA 1x: no motion vector draw accepts the scene's color ("DrawWithMotionVectors"), the first draw into it does
               if (!gd.mv_draws && !gd.mv.scene_color)
               {
                  gd.mv.scene_color = target;
                  gd.mv.scene_rtv = rtvs[0];
               }
            }
            const bool motion_vectors = gd.mv_draws && target && target == gd.scene_target &&
                                        SceneMotionVectors::DrawWithMotionVectors<G>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
            if (!motion_vectors)
            {
               SceneMotionVectors::UnbindBlendedTarget(&gd.mv, native_device_context, rtvs, dsv.get());
            }
            // Only the meshes placed by a camera jitter: the screen passes that test the scene depth keep their pixels
            bool jitter = false;
            if (gd.mv_draws && !motion_vectors && vertex_shader.camera_offset != 0)
            {
               jitter = SceneMotionVectors::DrawWithJitter<G>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
            }
#if DEVELOPMENT
            Mcp::Annotate(cmd_list_data, motion_vectors ? "mv" : (jitter ? "jitter" : "unpatched"));
            if (const SceneMotionVectors::MotionVectorReject reject = std::exchange(gd.mv.draw_reject, SceneMotionVectors::REJECT_COUNT); reject != SceneMotionVectors::REJECT_COUNT)
            {
               Mcp::Annotate(cmd_list_data, "mv_reject", int(reject));
            }
#endif
            if (motion_vectors || jitter)
               return true;
         }
      }
      PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_vertex_shader);
      PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_pixel_shader);
      return false;
   }

   // DLAA, FSR, XeSS or Luma TAA on the jittered scene, its depth (from the fill) and the motion vectors; the result goes back into the
   // scene's color, its alpha kept. False if it didn't draw (missing input, or the upscaler failed). "reactive_mask": the fill wrote
   // this scene's masks.
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool reactive_mask)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const decode_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("KFP SR Decode PS"));
      auto* const encode_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("KFP SR Encode PS"));
      if (!gd.mv.texture || !gd.mv.camera || !gd.mv.device_depth || !gd.mv.scene_color || !gd.mv.scene_rtv || !gd.sr_rgb_blend_state || !copy_vs || !decode_ps || !encode_ps)
         return false;
      const D3D11_TEXTURE2D_DESC scene_desc = GetTexture2DDesc(gd.mv.scene_color.get());
      if (scene_desc.Width == 0)
         return false;
      SR::InstanceData* const sr_instance_data = device_data.GetSRInstanceData();
      if (!sr_instance_data)
         return false;

      // The scene's view for the decode, in its render target view's format (the target may be typeless)
      if (gd.sr_scene != gd.mv.scene_color)
      {
         gd.sr_scene = gd.mv.scene_color;
         gd.sr_scene_srv.reset();
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
         gd.mv.scene_rtv->GetDesc(&rtv_desc);
         const D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc = CD3D11_SHADER_RESOURCE_VIEW_DESC(D3D11_SRV_DIMENSION_TEXTURE2D, rtv_desc.Format, 0, 1);
         native_device->CreateShaderResourceView(gd.sr_scene.get(), &srv_desc, &gd.sr_scene_srv);
      }
      EnsureSRTextures(native_device, &device_data, uint2{scene_desc.Width, scene_desc.Height}, std::addressof(gd.sr_output_srv), &gd.sr_input);
      if (!device_data.sr_output_color || !gd.sr_output_srv || !gd.sr_input.srv || !gd.sr_input.rtv || !gd.sr_scene_srv)
      {
         device_data.sr_suppressed = true;
         return false;
      }

      const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(reinterpret_cast<const float*>(gd.mv.camera->data() + VIEW_PROJECTION_OFFSET), /* row_vectors */ false);
      const SR::SettingsData settings_data = {
         .output_width = scene_desc.Width,
         .output_height = scene_desc.Height,
         .render_width = scene_desc.Width,
         .render_height = scene_desc.Height,
         // The fp16 mirror of the game's RGBA8 scene (1 = SDR white, the values above it kept by the upgrade), decoded to linear
         .hdr = true,
         // The motion vectors are UV deltas, previous minus current
         .mvs_x_scale = float(scene_desc.Width),
         .mvs_y_scale = float(scene_desc.Height),
         .auto_exposure = device_data.sr_type != SR::Type::FSR,
         .render_preset = dlss_render_preset,
      };
      sr_implementations[device_data.sr_type]->UpdateSettings(sr_instance_data, native_device_context, settings_data);

      // FSR requires a FOV (it errors on 0): a camera without an up axis or a usable projection keeps the last ones
      if (camera.vert_fov > 0.0)
      {
         gd.sr_vert_fov = float(camera.vert_fov);
      }
      if (camera.near_plane > 0.0)
      {
         gd.sr_near_plane = float(camera.near_plane);
         gd.sr_far_plane = float(camera.far_plane);
      }
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, decode_ps,
         gd.sr_scene_srv.get(), gd.sr_input.rtv.get(), scene_desc.Width, scene_desc.Height, true);
      const SR::SuperResolutionImpl::DrawData draw_data = {
         .reset = device_data.force_reset_sr,
         .output_color = device_data.sr_output_color.get(),
         .source_color = gd.sr_input.texture.get(),
         .motion_vectors = gd.mv.texture.get(),
         .depth_buffer = gd.mv.device_depth.get(),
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
         device_data.sr_suppressed = true;
         return false;
      }
      // RCAS on the linear output into the input (the upscaler is done reading it), then encoded back into the scene. The RGB write mask
      // keeps the scene's alpha (unknown use, not opaque).
      ID3D11ShaderResourceView* encode_source = gd.sr_output_srv.get();
      if (g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data))
      {
         DrawRCAS(native_device_context, device_data, gd.sr_output_srv.get(), gd.sr_input.rtv.get(), g_rcas_sharpness);
         encode_source = gd.sr_input.srv.get();
      }
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.sr_rgb_blend_state.get(), nullptr, copy_vs, encode_ps,
         encode_source, gd.mv.scene_rtv.get(), scene_desc.Width, scene_desc.Height, true);
      // Not while the bridge's helper starts (the color copied as it is): the next frame resets
      device_data.has_drawn_sr = sr_implementations[device_data.sr_type]->IsReady(sr_instance_data);
      return true;
   }

   // The depth and camera motion fill (see "Luma_KFP_MotionVectorFill.hlsl"), with the reactive masks if "write_reactive". The caller
   // caches and restores the state. False if it didn't run.
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_reactive)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("KFP Motion Vector Fill CS"));
      if (!fill_shader || !gd.mv.uav || !gd.mv.device_depth_uav || !gd.mv.camera || !gd.scene_depth_srv)
         return false;
      CB::MotionVectorFillConstants constants = {
         .jitter_ndc = {gd.mv.jitter_ndc[0], gd.mv.jitter_ndc[1]},
         .reactive_scale = g_sr_reactive_scale,
         .reactive_threshold = g_sr_reactive_threshold,
         .reactive_enabled = (write_reactive ? 1.f : 0.f),
         // Live: a finite projection (near ~0.1, far ~1000): the upscalers take the device depth as it is
         .depth_scale = 1.f,
      };
      for (int i = 0; i < 16; i++)
      {
         constants.reprojection.GetData()[i] = float(gd.mv.reprojection.GetData()[i]);
      }
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.mv.fill_buffer), &constants, sizeof(constants)))
         return false;
      // The depth and the motion vectors may be bound as targets
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      ID3D11Buffer* const buffer = gd.mv.fill_buffer.get();
      ID3D11ShaderResourceView* const srvs[2] = {gd.scene_depth_srv.get(), (write_reactive ? gd.mv.reactive_target_srv.get() : nullptr)};
      ID3D11UnorderedAccessView* const uavs[5] = {gd.mv.uav.get(), gd.mv.device_depth_uav.get(), (write_reactive ? gd.mv.reactive_uav.get() : nullptr), (write_reactive ? gd.mv.transparency_uav.get() : nullptr),
         (write_reactive ? gd.mv.reactive_previous_uav.get() : nullptr)};
      native_device_context->CSSetConstantBuffers(0, 1, &buffer);
      native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
      native_device_context->CSSetShader(fill_shader, nullptr, 0);
      const uint2 size = gd.mv.scene_size;
      native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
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

   // Ends the scene at the first pass after it: the fill (the last camera motion, the depth, the reactive masks), then the upscaler,
   // both before that pass reads the scene
   static void EndScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.mv.scene_open = false;
      gd.mv.scene_done = true;
      // The scene rendered this frame, also when no post pass flags it (Core's SR tick reads it)
      device_data.has_drawn_main_post_processing = true;
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The reactive and transparency & composition masks, written by the fill from what the alpha blended draws wrote
      const bool reactive = ReactiveMaskUsed(device_data) && gd.mv.reactive_target_srv;
      // A draws mask of another size than the scene's leaves the masks as they are
      bool write_reactive = reactive && gd.mv.reactive_uav && gd.mv.transparency_uav && gd.mv.reactive_previous_uav;
      if (reactive && GetViewTextureSize(gd.mv.reactive_target_srv.get()) == gd.mv.scene_size)
      {
         write_reactive = SceneMotionVectors::EnsureReactiveMasks(&gd.mv, native_device, native_device_context, gd.mv.scene_size, /*previous*/ true);
      }
      const bool filled = std::exchange(gd.mv.fill_pending, false) && FillMotionVectors(native_device, native_device_context, device_data, write_reactive);
      // The upscaler's depth comes from the fill
      if (gd.sr_active && filled)
      {
         [[maybe_unused]] const bool drawn = DrawUpscaler(native_device, native_device_context, device_data, write_reactive);
#if DEVELOPMENT
         gd.mv.stats.sr_draws += drawn;
#endif
         gd.aa_drawn = device_data.has_drawn_sr;
      }
      // Luma's SMAA without an upscaler
      else if (g_smaa_enable && !gd.sr_active && gd.mv.scene_color && gd.mv.scene_rtv && gd.sr_rgb_blend_state)
      {
         // Not a Texture2D: zeroed, skipped
         if (const D3D11_TEXTURE2D_DESC scene_desc = GetTexture2DDesc(gd.mv.scene_color.get()); scene_desc.Width != 0)
         {
            D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
            gd.mv.scene_rtv->GetDesc(&rtv_desc);
            [[maybe_unused]] const bool drawn = DrawSMAAIntoScene(native_device, native_device_context, device_data, gd.mv.scene_color.get(), scene_desc, gd.mv.scene_rtv.get(), rtv_desc.Format);
#if DEVELOPMENT
            gd.aa_stats.smaa_slot_b += drawn;
#endif
         }
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

   // Luma's SMAA on a copy of the scene (gamma 2.2 encoded, the values above 1 kept by the fp16 mirror), back into it through
   // "scene_rtv" without its alpha. "view_format": the render target view's (the scene may be typeless). The caller caches and restores
   // the state. True if it drew.
   static bool DrawSMAAIntoScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11Resource* scene, const D3D11_TEXTURE2D_DESC& scene_desc,
      ID3D11RenderTargetView* scene_rtv, DXGI_FORMAT view_format)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
      if (!copy_vs || !copy_ps || !EnsureFrameCopy(native_device, scene_desc, view_format, std::addressof(gd.tex_snapshot), std::addressof(gd.srv_snapshot)))
         return false;
      native_device_context->CopyResource(gd.tex_snapshot.get(), scene);
      if (!RunSMAA(native_device, native_device_context, device_data, gd.srv_snapshot.get()))
         return false;
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.sr_rgb_blend_state.get(), nullptr, copy_vs, copy_ps, gd.tex_smaa_out_srv.get(), scene_rtv,
         scene_desc.Width, scene_desc.Height, true);
      gd.aa_drawn = true;
      return true;
   }

   // The game's copy of the scene ends a scene no post pass ended (the fill and the upscaler run before the copy). The 2D draws between
   // the scene and the copy go into the upscaler's input too (the reactive mask covers the blended ones).
   static void EndSceneAtCopy(ID3D11Device* native_device, DeviceData& device_data, uint64_t src_resource)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!gd.mv.active || !gd.mv.scene_open || !gd.mv.scene_color || src_resource != reinterpret_cast<uintptr_t>(gd.mv.scene_color.get()))
         return;
#if DEVELOPMENT
      gd.mv.stats.ended_by = 0;
#endif
      com_ptr<ID3D11DeviceContext> native_device_context;
      native_device->GetImmediateContext(&native_device_context);
      EndScene(native_device, native_device_context.get(), device_data);
   }

   // "frame" into its single sample copy ("EnsureFrameCopy"), whose view is in "view_format" (the render target view's: the frame may
   // be typeless). With the game's MSAA the back buffer is multisampled: CopyResource can't copy that into one sample (the copy stayed
   // black), a resolve does. After the post chain's full screen passes its samples are equal.
   static void CopyFrame(ID3D11DeviceContext* native_device_context, ID3D11Texture2D* copy, ID3D11Texture2D* frame, const D3D11_TEXTURE2D_DESC& frame_desc, DXGI_FORMAT view_format)
   {
      if (frame_desc.SampleDesc.Count > 1)
      {
         native_device_context->ResolveSubresource(copy, 0, frame, 0, view_format);
      }
      else
      {
         native_device_context->CopyResource(copy, frame);
      }
   }

   static void CaptureUiBound(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, KungFuPandaGameDeviceData* gd, ID3D11Resource* frame_resource, DXGI_FORMAT view_format)
   {
      com_ptr<ID3D11Texture2D> frame;
      frame_resource->QueryInterface(&frame);
      if (!frame)
         return;
      D3D11_TEXTURE2D_DESC frame_desc = {};
      frame->GetDesc(&frame_desc);
      gd->ui_bound_valid = EnsureFrameCopy(native_device, frame_desc, view_format, std::addressof(gd->ui_bound), std::addressof(gd->ui_bound_srv));
      if (gd->ui_bound_valid)
      {
         CopyFrame(native_device_context, gd->ui_bound.get(), frame.get(), frame_desc, view_format);
      }
   }

   // The HDR display map in place on the frame ("target"), from a copy of it; see "Luma_KFP_DisplayMap.hlsl" (registered as "KFP Display
   // Map PS")
   static void DrawDisplayMap(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, ID3D11RenderTargetView* target)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const display_map_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("KFP Display Map PS"));
      if (!copy_vs || !display_map_ps)
         return;
      com_ptr<ID3D11Resource> frame_resource;
      target->GetResource(&frame_resource);
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
      target->GetDesc(&rtv_desc);
      // The map's source; captured again below, mapped
      CaptureUiBound(native_device, native_device_context, &gd, frame_resource.get(), rtv_desc.Format);
      if (!gd.ui_bound_valid)
         return;
      D3D11_TEXTURE2D_DESC frame_desc = {};
      gd.ui_bound->GetDesc(&frame_desc);
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData);
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, display_map_ps,
         gd.ui_bound_srv.get(), target, frame_desc.Width, frame_desc.Height);
      graphics_state.Restore(native_device_context);
      gd.display_mapped = true;
      CaptureUiBound(native_device, native_device_context, &gd, frame_resource.get(), rtv_desc.Format);
   }

   // The previous draw (a display map or a video in its target, "ui_bound_pending") has executed by now
   static void CapturePendingUiBound(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, KungFuPandaGameDeviceData* gd)
   {
      if (!gd->ui_bound_pending)
         return;
      CaptureUiBound(native_device, native_device_context, gd, gd->ui_bound_pending.get(), gd->ui_bound_pending_format);
      gd->ui_bound_pending.reset();
   }

   // The bound target becomes "ui_bound" at the next immediate draw
   static void MarkUiBound(ID3D11DeviceContext* native_device_context, KungFuPandaGameDeviceData* gd)
   {
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!rtv)
         return;
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
      rtv->GetDesc(&rtv_desc);
      gd->ui_bound_pending.reset();
      rtv->GetResource(&gd->ui_bound_pending);
      gd->ui_bound_pending_format = rtv_desc.Format;
   }

   // A post pass' output sized target is the frame ("post_target"); the bloom chain's reduced passes aren't
   static void TrackPostTarget(ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      if (rtv && GetViewTextureSize(rtv.get()).x >= uint32_t(device_data.output_resolution.x))
      {
         auto& gd = GetGameDeviceData(device_data);
         gd.post_target.reset();
         rtv->GetResource(&gd.post_target);
      }
   }

   // What draws over the scene starts with "scene_over_draw" (an immediate game draw the "scene_over" rule picked), and the display map
   // runs first, so it keeps the UI paper white and the present blit doesn't map it with the scene. Only on the frame: the last post
   // pass' target, or any output sized target (the UI may draw on another one).
   static void DrawDisplayMapOverScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, bool scene_over_draw)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!scene_over_draw || gd.display_mapped)
         return;
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      com_ptr<ID3D11Resource> target;
      if (rtv)
      {
         rtv->GetResource(&target);
      }
      bool frame = target && target == gd.post_target;
      if (target && !frame)
      {
         const auto size = GetViewTextureSize(rtv.get());
         frame = size.x == uint32_t(device_data.output_resolution.x) && size.y == uint32_t(device_data.output_resolution.y);
      }
      if (frame)
      {
         DrawDisplayMap(native_device, native_device_context, cmd_list_data, device_data, rtv.get());
      }
   }

   // The Bink video (VIDEO_PS). LumaData.CustomData3: drawn over the mapped frame (UI side, pre-scaled for the UI paper
   // white); else an in-world screen mapped with the scene later. "updated_cbuffers" skips Core's own bind of the settings. A video over
   // the mapped frame raises the bound: its AutoHDR goes above 1 by design.
   static void BindVideoCBuffers(ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, bool* updated_cbuffers)
   {
      auto& gd = GetGameDeviceData(device_data);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, 0, 0, gd.display_mapped ? 1.f : 0.f);
      *updated_cbuffers = true;
      if (gd.display_mapped)
      {
         MarkUiBound(native_device_context, &gd);
      }
   }

   // The present blit drawn again with "ui_bound" at t1 (LumaData.CustomData4), then the game's t1 back
   static void DrawPresentWithUiBound(ID3D11DeviceContext* native_device_context, KungFuPandaGameDeviceData* gd, std::function<void()>* original_draw_dispatch_func)
   {
      com_ptr<ID3D11ShaderResourceView> previous_t1;
      native_device_context->PSGetShaderResources(1, 1, &previous_t1);
      ID3D11ShaderResourceView* const ui_bound_srv = gd->ui_bound_srv.get();
      native_device_context->PSSetShaderResources(1, 1, &ui_bound_srv);
      (*original_draw_dispatch_func)();
      ID3D11ShaderResourceView* const previous_srv = previous_t1.get();
      native_device_context->PSSetShaderResources(1, 1, &previous_srv);
   }

   // What "SceneMotionVectors" (and "OpenScene") asks of the game
   struct MotionVectorGame : MotionVectorGameBase<MotionVectorGame>
   {
      static constexpr const char* log_tag = "Kung Fu Panda";
      static constexpr MotionVectorPatch::Layout layout = KFP::MotionVectorPatches::layout;
      static constexpr auto cameras = KFP::MotionVectorPatches::cameras;
      static constexpr auto tie_break_rows = KFP::MotionVectorPatches::tie_break_rows;
      static constexpr auto frame_camera = KFP::MotionVectorPatches::frame_camera;
   };

   // The game's IDirect3DDevice9* (0xB46D70), read where the SetGammaRamp wrapper (0x70ED50) loads it: test eax, eax; jz; push esi, edi,
   // eax; mov esi, eax; mov ecx, 0x180; mov edi, 0xB43D20; rep movsd (the game's copy of the ramp); mov ecx, [0xB46D70]; mov edx, [ecx];
   // mov eax, [edx + 0x54] (SetGammaRamp). Null on another build: no hook, dgVoodoo keeps the game's ramp.
   static IDirect3DDevice9* GetGameDevice()
   {
      static const bool known_build = []()
      {
         constexpr uint8_t gamma_code[] = {0x85, 0xC0, 0x74, 0x25, 0x56, 0x57, 0x50, 0x8B, 0xF0, 0xB9, 0x80, 0x01, 0x00, 0x00, 0xBF, 0x20,
            0x3D, 0xB4, 0x00, 0xF3, 0xA5, 0x8B, 0x0D, 0x70, 0x6D, 0xB4, 0x00, 0x8B, 0x11, 0x8B, 0x42, 0x54};
         const bool known = MatchesExeCode(0x70ED50, gamma_code);
         if (!known)
         {
            reshade::log::message(reshade::log::level::warning, "[Kung Fu Panda] Unknown exe build: the brightness slider isn't read");
         }
         return known;
      }();
      return (known_build ? *reinterpret_cast<IDirect3DDevice9* const*>(0xB46D70) : nullptr);
   }

   // The weighted resolve reads the samples of the MSAA back buffer, and SMAA's predication sample 0 of the MSAA depth, which dgVoodoo
   // creates without a shader resource bind (the back buffer's fp16 mirror copies it). The bind flag only: the formats stay as created.
   static bool OnCreateResource(reshade::api::device* device, reshade::api::resource_desc& desc, reshade::api::subresource_data* initial_data, reshade::api::resource_usage initial_state)
   {
      if (desc.type != reshade::api::resource_type::texture_2d || desc.texture.samples <= 1 || (desc.usage & reshade::api::resource_usage::shader_resource) != 0)
         return false;
      const bool color = (desc.usage & reshade::api::resource_usage::render_target) != 0 && (desc.texture.format == reshade::api::format::r8g8b8a8_typeless || desc.texture.format == reshade::api::format::r8g8b8a8_unorm);
      const bool depth = (desc.usage & reshade::api::resource_usage::depth_stencil) != 0 && desc.texture.format == reshade::api::format::r24_g8_typeless;
      if (!color && !depth)
         return false;
      desc.usage |= reshade::api::resource_usage::shader_resource;
      return true;
   }

public:
   // Core's motion vector events (the motion vector target in every blend state, the tracked bindings and the vc4 copies), and the MSAA
   // targets' shader resource bind
   static void SetEvents(bool enable)
   {
      SceneMotionVectors::SetEvents<GetSceneMotionVectors>(enable);
      if (enable)
      {
         reshade::register_event<reshade::addon_event::create_resource>(OnCreateResource);
      }
      else
      {
         reshade::unregister_event<reshade::addon_event::create_resource>(OnCreateResource);
      }
   }

   // What "DllMain" sets before Core starts: the mirrored writers, the replacements it binds and the development names
   static void ConfigureLoad()
   {
      // The brightness slider is a D3D9 SetGammaRamp, which dgVoodoo forwards to the OS device ramp and distorts HDR output
      allow_disabling_gamma_ramp = true;
      // The back buffer is mirrored at the scene's first material draw. The bloom chain's 1/4 and 1/8 res targets go fp16 at their
      // writers (only their exact sizes pass, see "OnInitSwapchain"): its haze covers the whole frame and 8 bits banded it. The chain
      // keeps its UNORM range through the "SATURATE" patch, so nothing goes negative or above vanilla.
      AutoUpgradeWriters({apply_pixel_shaders, KFP::bright_pass_pixel_shaders, KFP::bloom_blur_pixel_shaders});
      // The bright passes and depth of field keep their shaders: no clamp or LDR-only math beyond what the clamp patches restore
      // ("PatchShaderBytecodeSync"). dgVoodoo's present blits have no 2.81.3 twin (the same bytecode in both).
      constexpr ShaderRedirect redirects[] = {
         {"KFP_BloomDownsample", BLOOM_BOX_PS, BLOOM_BOX_V281_PS},
         {"KFP_GodRays", KFP::god_rays_pixel_shaders[0], KFP::god_rays_pixel_shaders[1]},
         {"KFP_Composite", BLOOM_COMPOSITE_PS, BLOOM_COMPOSITE_V281_PS},
         {"KFP_ColorFilter", COLOR_FILTER_COMPOSITE_PS, COLOR_FILTER_COMPOSITE_V281_PS},
         {"KFP_Video", VIDEO_PS, VIDEO_V281_PS},
         {"KFP_Present", PRESENT_BLIT_PS},
         {"KFP_PresentRamp", PRESENT_RAMP_BLIT_PS},
      };
      RedirectShaders(redirects);

#if DEVELOPMENT
      forced_shader_names.emplace(BLOOM_COMPOSITE_PS, "Bloom Composite");
      forced_shader_names.emplace(COLOR_FILTER_COMPOSITE_PS, "Bloom Composite + ColorFilter");
      forced_shader_names.emplace(DOF_PS, "Depth of Field");
      forced_shader_names.emplace(BLOOM_BOX_PS, "Bloom 16-tap Box");
      forced_shader_names.emplace(KFP::bright_pass_pixel_shaders[2], "Bloom Bright Pass");
      forced_shader_names.emplace(KFP::bloom_blur_pixel_shaders[2], "Bloom 4-tap Downsample");
      forced_shader_names.emplace(KFP::bloom_blur_pixel_shaders[4], "Bloom 13-tap Blur");
      forced_shader_names.emplace(VIDEO_PS, "Video (Bink, BT.601 limited)");
      forced_shader_names.emplace(PRESENT_BLIT_PS, "dgVoodoo Present Blit");
      forced_shader_names.emplace(PRESENT_RAMP_BLIT_PS, "dgVoodoo Present Blit (Gamma Ramp)");
#endif
   }

   void OnInit(bool async) override
   {
      ExeFixes::Apply();
      sr_game_tooltip = "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\nNone of them runs with FSAA on in the game's options.\n";
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP Display Map PS"),
         ShaderDefinition{.file_name = "Luma_KFP_DisplayMap", .type = reshade::api::pipeline_subobject_type::pixel_shader});
      // The scene stays gamma encoded (1 = paper white) up to the display map ("DrawDisplayMap"), pre-scaled by Game/UI paper white
      // (UI_DRAW_TYPE 2); the composition encodes scRGB.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1'); // Gamma 2.2 in and out, as the other D3D9 games under the same wrapper
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // Scene and UI paper white sliders (the UI one needs UI_DRAW_TYPE >= 1 and no OS reference white)
      use_os_reference_white_level = false;

      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.ColorGradingIntensity = 1.f; // The ColorFilter grade's strength ("KFP_ColorFilter")
      default_luma_global_game_settings.Dithering = 1.f;
      // The videos bypass the scene: without AutoHDR they sit flat at paper white. BL2's and Mirror's Edge's pair.
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      // The game's gamma ramp ("GammaRamp"), reaching the display map
      default_luma_global_game_settings.GammaRampExponent = 1.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;
      // Live: the game's translations bind cb0-cb4 only
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // DLSS/FSR/XeSS/Luma TAA: their depth and the camera motion from the scene depth, the CPU copies of vc4 (dgVoodoo maps it or
      // updates it), and the motion vector target written by every blend state
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP Motion Vector Fill CS"),
         ShaderDefinition{.file_name = "Luma_KFP_MotionVectorFill", .type = reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP SR Decode PS"),
         ShaderDefinition{.file_name = "Luma_KFP_SRGamma", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "decode_ps"});
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP SR Encode PS"),
         ShaderDefinition{.file_name = "Luma_KFP_SRGamma", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "encode_ps"});
      // Core registers the 6 SMAA passes and RCAS; these are the game's own. SMAA predication: the scene depth -> R8 plane-deviation
      // edge-ness
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP Depth Edges CS"),
         ShaderDefinition{.file_name = "Luma_KFP_DepthEdges", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // With the game's MSAA: sample 0 of the multisampled depth
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP Depth Edges MS CS"),
         ShaderDefinition{.file_name = "Luma_KFP_DepthEdges", .type = reshade::api::pipeline_subobject_type::compute_shader, .defines_data = {{"DEPTH_MULTISAMPLED", "1"}}});
      // The weighted MSAA resolve ("OverrideResolveTextureRegion"), plain 1 / (1 + max channel) weights: no auto exposure
      native_shaders_definitions.emplace(CompileTimeStringHash("MSAA Resolve PS"), ShaderDefinition{.file_name = "Luma_MSAAResolve_PS", .type = reshade::api::pipeline_subobject_type::pixel_shader});
      // SMAA T2x's own passes ("SMAA_T2X" in "Luma_SMAA_impl.hlsl"). The edge detection and the vertex shaders are 1x's.
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP SMAA T2x Blending Weight Calculation PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP SMAA T2x Neighborhood Blending PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("KFP SMAA T2x Resolve PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      SetEvents(true);

#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"smaa_predication", &g_smaa_predication}, {"mv_enable", &g_mv_enable}, {"mv_debug_view", &g_mv_debug_view},
         {"mv_force_jitter", &g_mv_force_jitter}, {"sr_reactive_enable", &g_sr_reactive_enable}, {"sr_reactive_debug_view", &g_sr_reactive_debug_view},
         {"msaa_resolve_enable", &g_msaa_resolve_enable}, { "msaa_coverage_enable",
            &g_msaa_coverage_enable }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"smaa_pred_tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f},
         {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}});
      Mcp::RegisterCounters({{"res.native_w", &ExeFixes::native_width}, {"res.native_h", &ExeFixes::native_height}, {"res.patched", &ExeFixes::resolution_patched}, { "res.maps_patched",
                                &ExeFixes::maps_patched }});
      Mcp::RegisterCounters({{"fps.step_us", &ExeFixes::FrameRate::step_us}, { "fps.clamped_steps",
                                &ExeFixes::FrameRate::clamped_steps }});
      Mcp::RegisterToggles({{ "unlock_frame_rate",
         &g_unlock_frame_rate }});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.output", tex_smaa_out), MCP_GAME_TEXTURE("smaa.pred_mask", tex_pred), MCP_GAME_TEXTURE("mv.velocity", mv.texture),
         MCP_GAME_TEXTURE("mv.depth", mv.device_depth), MCP_GAME_TEXTURE("sr.reactive", mv.reactive), MCP_GAME_TEXTURE("sr.transparency", mv.transparency),
         MCP_GAME_TEXTURE("sr.draws_mask", mv.reactive_target), MCP_GAME_TEXTURE("sr.input", sr_input.texture), MCP_GAME_TEXTURE("sr.output", sr_output_srv),
         MCP_GAME_TEXTURE("smaa.snapshot", tex_snapshot), MCP_GAME_TEXTURE("smaa.rcas_input", tex_rcas_in),
         MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames.textures[0]), MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames.textures[1]), MCP_GAME_TEXTURE("scene.depth", scene_depth)});
#endif
   }

   // The bloom chain's targets, from the back buffer's size (Game.exe "FUN_0082d120" / "FUN_0082d0a0"): a quarter and an eighth, each
   // side rounded up to 16 (960x544 and 480x272 at 4K). Their aspect is off 16:9 by more than the aspect filter's pixel.
   void OnInitSwapchain(reshade::api::swapchain* swapchain) override
   {
      const DeviceData& device_data = *swapchain->get_device()->get_private_data<DeviceData>();
      const uint32_t width = uint32_t(device_data.output_resolution.x + 0.5f);
      const uint32_t height = uint32_t(device_data.output_resolution.y + 0.5f);
      const std::unique_lock lock(ResourceUpgradeManager::mutex);
      texture_format_upgrades_2d_custom_sizes = {{((width / 4) + 15) & ~15u, ((height / 4) + 15) & ~15u}, {((width / 8) + 15) & ~15u, ((height / 8) + 15) & ~15u}};
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new KungFuPandaGameDeviceData;
      auto& gd = GetGameDeviceData(device_data);
      // The upscaler's and the scene's end SMAA's output go back into the scene without its alpha (unknown use, not opaque)
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
      native_device->CreateBlendState(&blend_desc, &gd.sr_rgb_blend_state);
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      SceneMotionVectors::RegisterDevValues(gd.mv, &device_data);
      const auto& stats = gd.last_aa_stats;
      Mcp::RegisterCounters({{"aa.smaa_slot_b", &stats.smaa_slot_b}, {"aa.t2x_resolves", &stats.t2x_resolves}, {"aa.t2x_active", &stats.t2x_active},
                               {"aa.msaa_resolves", &stats.msaa_resolves}, {"aa.msaa_coverage", &stats.msaa_coverage}, { "aa.smaa_msaa",
                                  &stats.smaa_msaa }},
         &device_data);
#endif
   }

   void OnDestroyDeviceData(DeviceData& device_data) override
   {
      GammaRamp::Uninstall();
#if DEVELOPMENT
      Mcp::Unregister(&device_data);
#endif
      Game::OnDestroyDeviceData(device_data);
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      // Installed once the game's device exists, again after a new one
      if (IDirect3DDevice9* const d3d9_device = GetGameDevice())
      {
         GammaRamp::Install(d3d9_device);
      }
      if (const float exponent = GammaRamp::exponent; cb_luma_global_settings.GameSettings.GammaRampExponent != exponent)
      {
         cb_luma_global_settings.GameSettings.GammaRampExponent = exponent;
         device_data.cb_luma_global_settings_dirty = true;
      }

      auto& gd = GetGameDeviceData(device_data);
      gd.open_refused_dsv = nullptr;
      gd.scene_target.reset();

      // DLSS/FSR/XeSS/Luma TAA: the history restarts after any frame it didn't draw (menus, loading, just picked); the selection and the
      // motion vector state are fixed here for the next frame (see "sr_active")
      gd.mv_jitter_allowed = device_data.has_drawn_sr;
      const bool msaa_was_active = gd.msaa_active;
      gd.msaa_active = std::exchange(gd.msaa_resolved, false);
      if (gd.msaa_active && !msaa_was_active)
      {
         reshade::log::message(reshade::log::level::warning, "[Kung Fu Panda] The game's FSAA (MSAA) is on: DLAA, FSR, XeSS, Luma TAA and SMAA T2x stay off until FSAA is off in the game's options");
      }
      // Not on a multisampled scene ("OpenScene" refuses its depth): with MSAA the upscalers stay off
      gd.sr_active = LatchSRFrame(device_data) && !gd.msaa_active;
      // Luma's SMAA gives way to an upscaler. It runs at the scene's end (with the motion vector path's scene tracking). T2x runs on the
      // upscalers' motion vectors; turned off, its frames go, and the motion vectors go as when no upscaler is picked.
      // Without its shaders (still compiling, failed) Luma's SMAA doesn't track the scene
      const bool smaa_available = g_smaa_enable && HasSMAAShaders(device_data);
#if DEVELOPMENT
      gd.aa_stats.t2x_active = gd.t2x_active;
      gd.last_aa_stats = std::exchange(gd.aa_stats, {});
#endif
      gd.aa_drawn = false;
      gd.display_mapped = false;
      gd.scene_applied = false;
      gd.post_target.reset();
      gd.ui_bound_pending.reset();
      gd.ui_bound_valid = false;
      gd.t2x_phase = -1;
      gd.mv_filled = false;
      const bool t2x_was_active = gd.t2x_active;
      gd.t2x_active = g_smaa_enable && g_smaa_t2x && !gd.sr_active && !gd.msaa_active;
      if (t2x_was_active && !gd.t2x_active)
      {
         gd.t2x_frames.Release();
         device_data.release_sr_resources = true;
      }
      gd.t2x_frames.ReleaseIfIdle(cb_luma_global_settings.FrameIndex, IDLE_RELEASE_FRAMES);
      // SMAA's resources go once it's turned off, replaced by an upscaler that drew (Bayonetta's) or stopped running (MEM-11)
      if ((gd.tex_smaa_out || gd.tex_snapshot) && (!g_smaa_enable || gd.mv_jitter_allowed || cb_luma_global_settings.FrameIndex - gd.smaa_frame > IDLE_RELEASE_FRAMES))
      {
         gd.ReleaseSMAAScratch();
         ReleaseSMAAIntermediates(device_data);
      }
      // SMAA 1x at the scene's end only tracks the scene (no motion vector draws, see "mv_draws"); the buffer hooks still copy the vc4
      // uploads its frame camera comes from
      const bool smaa_scene_end = smaa_available && !gd.sr_active;
      const bool mv_draws = gd.sr_active || gd.t2x_active || g_mv_enable;
      const bool mv_draws_were = std::exchange(gd.mv_draws, mv_draws);
      // The uploads the buffer hooks missed while motion vectors were off make every earlier copy stale
      const bool mv_active = mv_draws || smaa_scene_end;
      const bool mv_was_active = gd.mv.active.exchange(mv_active);
      if (!mv_was_active && mv_active)
      {
         gd.mv.constants.Restart();
      }
      // None picked: Core stopped the SR bridge's helper ("ReleaseResources"), our upscaler inputs and output go too. Recreated when an
      // upscaler is picked again (the helper takes seconds to start).
      const bool release_sr = device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false);
      if (release_sr)
      {
         gd.ReleaseSRInputs();
         gd.sr_scene.reset();
         gd.sr_scene_srv.reset();
      }
      // The motion vector draws stopped (also SMAA turned off with no upscaler, which sets no "release_sr_resources"): their targets and
      // the vc4 copies the object tables hold
      if (!mv_draws && (release_sr || mv_draws_were || (mv_was_active && !mv_active)))
      {
         const std::unique_lock lock(gd.mv.mutex);
         // The scene tracking stopped too: everything, so a resize after None doesn't keep the old scene and depth alive
         if (mv_active)
         {
            gd.mv.ReleaseDrawResources();
         }
         else
         {
            gd.mv.ReleaseSceneResources();
            gd.scene_depth.reset();
            gd.scene_depth_srv.reset();
         }
      }
      // The game's MSAA keeps the scene tracking active (SMAA at the scene's end) with no scene to take the camera: retaken at the next
      // frame's first scene draw, so a projection change (FOV) reaches SMAA's predication
      if (gd.msaa_active && !gd.mv.scene_open)
      {
         const std::unique_lock lock(gd.mv.mutex);
         gd.mv.camera.reset();
      }
      gd.mv.constants.TrimPool(gd.mv.active);
#if DEVELOPMENT
      gd.mv.stats.constants_pool = uint32_t(gd.mv.constants.pool.size());
#endif
      // The reactive masks go once the fill stopped writing them (DLSS, the masks off)
      if (gd.mv.reactive_target && cb_luma_global_settings.FrameIndex - gd.mv.sr_reactive_frame > IDLE_RELEASE_FRAMES)
      {
         const std::unique_lock lock(gd.mv.mutex);
         gd.mv.ReleaseReactiveMasks();
      }
      // A scene nothing ended ends here: its jitter must not reach the next frame's draws before its first mesh
      gd.mv.scene_open = false;
      gd.mv.scene_done = false;
      gd.mv.frame_ended = true;
      gd.mv.fill_pending = false;
      // The upscalers' mip bias, once the upscaler draws (Core biases the upgraded samplers)
      SetTextureMipLodBias(nullptr, device_data, ((gd.sr_active && gd.mv_jitter_allowed) ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
#if DEVELOPMENT
      gd.mv.last_stats = std::exchange(gd.mv.stats, {});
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
   }

   void LoadConfigs() override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", gs.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", gs.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "MSAAResolveEnable", g_msaa_resolve_enable);
#if DEVELOPMENT
      reshade::get_config_value(nullptr, NAME, "SMAAPredication", g_smaa_predication);
      reshade::get_config_value(nullptr, NAME, "SMAAPredicationTolerance", g_smaa_pred_tolerance);
#endif
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;
      ImGui::SeparatorText("Anti-Aliasing");
      const auto& gd = GetGameDeviceData(device_data);
      if (gd.msaa_active)
      {
         ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "FSAA is on: DLAA, FSR, XeSS, Luma TAA and SMAA T2x need FSAA off in the game's options.");
      }
      // The HDR-weighted resolve and alpha to coverage: both act only with the game's MSAA on (Saints Row's merged toggle)
      ImGui::BeginDisabled(!gd.msaa_active);
      DrawSettingCheckbox("Luma MSAA Enable", "MSAAResolveEnable", &g_msaa_resolve_enable, true, "Replaces the game's MSAA with an HDR-aware one (smoother edges on bright lights; requires FSAA enabled in the game's options; not used with DLSS/FSR/XeSS or Luma TAA).", !gd.msaa_active);
      ImGui::EndDisabled();
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA. With the game's MSAA SMAA runs on the resolved scene
      // ("OverrideResolveTextureRegion").
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Adds SMAA anti-aliasing on top of the game's own MSAA (or alone with it off; not used with DLSS/FSR/XeSS or Luma TAA).", gd.sr_active);
      // T2x needs the motion vectors, which a multisampled scene doesn't get
      const bool t2x_unavailable = gd.sr_active || gd.msaa_active;
      ImGui::BeginDisabled(!g_smaa_enable || t2x_unavailable);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS, Luma TAA or the game's MSAA (FSAA in the game's options).", t2x_unavailable);
      ImGui::EndDisabled();
      ImGui::BeginDisabled(!g_smaa_enable && !gd.sr_active);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      ImGui::EndDisabled();
#if DEVELOPMENT
      DrawSettingCheckbox("SMAA Predication", "SMAAPredication", &g_smaa_predication, true, nullptr);
      DrawSettingSlider("SMAA Predication Tolerance", "SMAAPredicationTolerance", &g_smaa_pred_tolerance, 0.02f, 0.002f, 0.2f, nullptr, "%.3f", ImGuiSliderFlags_Logarithmic);
#endif

      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f,
         "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");
      // The ColorFilter grade's strength ("KFP_ColorFilter", gameplay and cutscenes); no effect where only the plain composite draws
      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &gs.ColorGradingIntensity, gs_def.ColorGradingIntensity, 0.f, 1.f,
         "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      ImGui::SeparatorText("Bloom");
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &gs.BloomIntensity, gs_def.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

      ImGui::SeparatorText("Effects");
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &gs.VideoAutoHDREnable, gs_def.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");
      if (gs.VideoAutoHDREnable > 0.5f)
      {
         DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &gs.VideoAutoHDRBoost, gs_def.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      }
      DrawSettingCheckbox("Dithering", "Dithering", &gs.Dithering, gs_def.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      // Session-only (as Bayonetta's), never saved: a stale "on" would look like a broken HUD
      ImGui::Checkbox("Hide Gameplay UI", &hide_ui);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }

      ImGui::SeparatorText("Fixes");
      if (ExeFixes::panda_asi)
      {
         ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "Panda.asi detected: its frame rate, resolution and texture settings are used; remove it to use Luma's.");
      }
      else if (!ExeFixes::exe_supported)
      {
         ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "Unsupported Game.exe version: these fixes need version 1.0.0.57.");
      }
      ImGui::BeginDisabled(!ExeFixes::FrameRate::installed);
      DrawSettingCheckbox("Unlock Frame Rate", "UnlockFrameRate", &g_unlock_frame_rate, true,
         "Removes the game's 30 FPS cap, at the right game speed.");
      ImGui::EndDisabled();
      ImGui::BeginDisabled(ExeFixes::panda_asi || !ExeFixes::exe_supported);
      DrawSettingCheckbox("Native Resolution", "NativeResolution", &g_native_resolution, true,
         "Adds your display's resolution to the game's options and makes it the default (a resolution you already picked is kept).\nRequires a game restart.");
      DrawSettingCheckbox("High Resolution Shadows and Depth", "HighResolutionMaps", &g_high_resolution_maps, true,
         "Sharper shadows, and cleaner depth of field and water edges, sized to your display's resolution.\nRequires a game restart.");
      ImGui::EndDisabled();

#if DEVELOPMENT
      ImGui::SeparatorText("Motion Vectors (DLSS/FSR/XeSS/Luma TAA)");
      ImGui::Checkbox("MV Enable", &g_mv_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Draws the scene with the motion vector shaders without an upscaler. The image must not change; the debug view is\nblack with a static camera and lights up only what moves. Not saved.");
      }
      ImGui::Checkbox("MV Debug View", &g_mv_debug_view);
      ImGui::Checkbox("MV Force Jitter", &g_mv_force_jitter);
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      ImGui::Checkbox("Reactive Mask Debug View", &g_sr_reactive_debug_view);
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Kung Fu Panda\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, SMAA (with T2x) and an HDR-aware MSAA, plus 16x anisotropic filtering.\n"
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

   // The forward passes' "BLEND_INPUT" output clamp and the bloom chain's "SATURATE" (its reduced targets were UNORM); null for any other
   // shader
   std::unique_ptr<std::byte[]> PatchShaderBytecodeSync(const std::byte* code, size_t& size, reshade::api::pipeline_subobject_type type, uint64_t shader_hash, const std::byte* shader_object, size_t shader_object_size) override
   {
      if (type != reshade::api::pipeline_subobject_type::pixel_shader)
         return nullptr;
      if (std::ranges::binary_search(saturate_pixel_shaders, uint32_t(shader_hash)))
         return DXBC::ClampOutput0(code, &size, DXBC::Output0Clamp::SATURATE);
      if (std::ranges::binary_search(blend_input_pixel_shaders, uint32_t(shader_hash)))
         return DXBC::ClampOutput0(code, &size, DXBC::Output0Clamp::BLEND_INPUT);
      return nullptr;
   }

   // The scene copy (CopyResource without MSAA) before the bloom chain ends a scene no post pass ended
   bool OverrideCopyResource(ID3D11Device* native_device, DeviceData& device_data, uint64_t& dst_resource, uint64_t& src_resource) override
   {
      EndSceneAtCopy(native_device, device_data, src_resource);
      return false;
   }

   // The game's MSAA resolves on the fp16 mirror (the scene copy the post chain reads, and the present's): Core's weighted one instead,
   // on the samples as they are (no auto exposure: gamma 2.2 encoded, 1 = paper white), as Bayonetta's. Alpha, the glow mask the post
   // passes threshold at 129/255, keeps the hardware resolve's average. A pair it can't bind keeps the hardware resolve. Then SMAA on
   // the scene copy, the frame's first resolve after a material drew and before any post pass (SMAA on top of the game's MSAA, as
   // Bayonetta and Saints Row: The Third).
   bool OverrideResolveTextureRegion(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, uint64_t dst_resource, uint64_t src_resource, DXGI_FORMAT format) override
   {
      if (format != DXGI_FORMAT_R16G16B16A16_FLOAT || native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
         return false;
      auto& gd = GetGameDeviceData(device_data);
      gd.msaa_resolved = true;
      ID3D11Resource* const source = reinterpret_cast<ID3D11Resource*>(src_resource);
      ID3D11Resource* const dest = reinterpret_cast<ID3D11Resource*>(dst_resource);
      bool resolved = false;
      if (g_msaa_resolve_enable)
      {
         // Held through the draw so a shader reload can't release them mid-use
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         resolved = DrawMSAAResolve(native_device, native_device_context, device_data, source, dest, format);
#if DEVELOPMENT
         gd.aa_stats.msaa_resolves += resolved;
#endif
      }
      if (!g_smaa_enable || gd.sr_active || !gd.scene_applied || gd.post_target || gd.aa_drawn || !gd.sr_rgb_blend_state)
         return resolved;
      if (!resolved)
      {
         native_device_context->ResolveSubresource(dest, 0, source, 0, format);
      }
      // As at the scene's end without MSAA: SMAA of a copy, back into the scene without its alpha
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      const D3D11_TEXTURE2D_DESC scene_desc = GetTexture2DDesc(dest);
      const D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {.Format = format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D};
      com_ptr<ID3D11RenderTargetView> scene_rtv;
      if ((scene_desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0 && SUCCEEDED(native_device->CreateRenderTargetView(dest, &rtv_desc, &scene_rtv)))
      {
         [[maybe_unused]] const bool drawn = DrawSMAAIntoScene(native_device, native_device_context, device_data, dest, scene_desc, scene_rtv.get(), format);
#if DEVELOPMENT
         gd.aa_stats.smaa_msaa += drawn;
#endif
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
      return true;
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      const bool is_immediate = native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
      auto& gd = GetGameDeviceData(device_data);
      // The v2.87 twin of a dgVoodoo 2.81.3 (the Linux zip, ps_4_0) translation of a pass keyed by one hash (the same D3D9 blob and
      // alpha test), from "pixel_shader_hashes_from_v281"; any other hash as it is
      const uint32_t pixel_shader_hash = [](uint32_t hash)
      {
         for (const auto& [v281_hash, v287_hash] : pixel_shader_hashes_from_v281)
         {
            if (v281_hash == hash)
               return v287_hash;
         }
         return hash;
      }(uint32_t(original_shader_hashes.pixel_shaders[0]));
      if (is_immediate)
      {
         CapturePendingUiBound(native_device, native_device_context, &gd);
      }
      const bool can_redraw = original_draw_dispatch_func && *original_draw_dispatch_func;
      // A game draw that can be drawn again with patched shaders (not Luma's, nor one whose shader Luma replaced: "is_custom_pass")
      const bool game_draw = !is_custom_pass && can_redraw;
      const bool apply = std::ranges::binary_search(apply_pixel_shaders, pixel_shader_hash);
      // The first post pass (the bloom downsample reading the scene copy) also ends the scene for the upscalers ("DrawSceneMotionVectors"),
      // unless the scene copy already did ("OverrideCopyResource")
      const bool post = std::ranges::binary_search(post_pixel_shaders, pixel_shader_hash);
      if (is_immediate && post)
      {
         // The scene rendered this frame
         device_data.has_drawn_main_post_processing = true;
         TrackPostTarget(native_device_context, device_data);
      }
      // "scene_over": after an output sized post pass (the composite, or depth of field after it), the first game draw that isn't one (2D
      // particles, the fixed-function HUD, subtitles). Without one (no post chain): the first fixed-function UI draw while no material drew
      // (the menus). Frames with neither, videos and 2.81.3's fixed-function UI (hashes unknown) are mapped by the present blit.
      if (is_immediate && apply)
      {
         gd.scene_applied = true;
      }
      bool scene_over = std::ranges::binary_search(ui_pixel_shaders, pixel_shader_hash) && !gd.scene_applied;
      if (gd.post_target)
      {
         scene_over = !post;
      }
      DrawDisplayMapOverScene(native_device, native_device_context, cmd_list_data, device_data, is_immediate && scene_over && !is_custom_pass);
      // "Hide Gameplay UI": the draws over the mapped frame into an output sized target (the frame), menus included. Offscreen targets
      // stay: Scaleform's glyph cache is drawn with the UI shaders, and the game never rasterizes a cached glyph again. Videos stay.
      if (hide_ui && is_immediate && gd.display_mapped && !is_custom_pass && pixel_shader_hash != VIDEO_PS && pixel_shader_hash != PRESENT_BLIT_PS && pixel_shader_hash != PRESENT_RAMP_BLIT_PS)
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         if (rtv)
         {
            const auto size = GetViewTextureSize(rtv.get());
            if (size.x == uint32_t(device_data.output_resolution.x) && size.y == uint32_t(device_data.output_resolution.y))
               return DrawOrDispatchOverrideType::Skip;
         }
      }
      if (is_immediate && pixel_shader_hash == VIDEO_PS)
      {
         BindVideoCBuffers(native_device_context, cmd_list_data, device_data, stages, &updated_cbuffers);
      }

      TrackSceneDepthWithoutScene(native_device, native_device_context, device_data, is_immediate && game_draw && apply);
      if (DrawSceneMotionVectors<MotionVectorGame>(native_device, native_device_context, cmd_list_data, device_data, stages, original_shader_hashes, original_draw_dispatch_func, is_immediate, game_draw,
             !gd.mv.scene_done && post, apply, pixel_shader_hash))
         return DrawOrDispatchOverrideType::Replaced;
      // MSAA (4x and up, as Mirror's Edge and Bayonetta: 2x gives a coarser edge than the alpha test): the alpha tested materials'
      // draws (foliage, grass) into the multisampled scene with their alpha to coverage version, the game's shader put back after. The
      // game's foliage is alpha blended, so this stays idle in the scenes seen so far.
      if (g_msaa_resolve_enable && g_msaa_coverage_enable && gd.msaa_active && is_immediate && game_draw && original_shader_hashes.pixel_shaders[0] != SHADER_HASH_NONE)
      {
         // The target first: most draws with MSAA on (the UI, post) aren't multisampled, and need no shader lookup
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
         if (rtv)
         {
            rtv->GetDesc(&rtv_desc);
         }
         com_ptr<ID3D11Resource> rt;
         if (rtv_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS || rtv_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
         {
            rtv->GetResource(&rt);
         }
         if (GetTexture2DDesc(rt.get()).SampleDesc.Count >= 4)
         {
            if (ID3D11PixelShader* const coverage_shader = SceneMotionVectors::GetPatchedShader<MotionVectorGame, ID3D11PixelShader>(&gd.mv, native_device, device_data, uint32_t(original_shader_hashes.pixel_shaders[0]), cmd_list_data.pipeline_state_original_pixel_shader, COVERAGE_PATCH).shader.get())
            {
               com_ptr<ID3D11PixelShader> game_shader;
               native_device_context->PSGetShader(&game_shader, nullptr, nullptr);
               native_device_context->PSSetShader(coverage_shader, nullptr, 0);
               (*original_draw_dispatch_func)();
               native_device_context->PSSetShader(game_shader.get(), nullptr, 0);
#if DEVELOPMENT
               gd.aa_stats.msaa_coverage++;
#endif
               return DrawOrDispatchOverrideType::Replaced;
            }
         }
      }
      if (pixel_shader_hash == PRESENT_BLIT_PS || pixel_shader_hash == PRESENT_RAMP_BLIT_PS)
      {
         // The present blit bounds what drew after the display map by "ui_bound" (t1, LumaData.CustomData4), drawn here to restore t1.
         // "updated_cbuffers" skips Core's own bind of the settings, which the display map reads.
         const bool present_ui_bound = is_immediate && gd.ui_bound_valid && can_redraw;
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, gd.display_mapped, 0, 1.f, present_ui_bound ? 1.f : 0.f);
         updated_cbuffers = true;
         gd.display_mapped = false;
         if (present_ui_bound)
         {
            DrawPresentWithUiBound(native_device_context, &gd, original_draw_dispatch_func);
            return DrawOrDispatchOverrideType::Replaced;
         }
      }
      return DrawOrDispatchOverrideType::None;
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      const char* project_name = PROJECT_NAME;
      const char* cleared_project_name = ((project_name[0] == '_') ? (project_name + 1) : project_name);

      uint32_t mod_version = 1;
      Globals::SetGlobals(cleared_project_name, "Kung Fu Panda Luma mod", "", mod_version);

      KungFuPanda::ConfigureLoad();
      game = new KungFuPanda();

#if DEVELOPMENT
      Mcp::RegisterShaderTags("post", post_pixel_shaders);
      Mcp::RegisterShaderTags("apply", apply_pixel_shaders);
      Mcp::RegisterShaderTags("saturate", saturate_pixel_shaders);
      Mcp::RegisterShaderTags("blend_input", blend_input_pixel_shaders);
      for (const auto& [v281_hash, v287_hash] : pixel_shader_hashes_from_v281)
      {
         if (const auto name = forced_shader_names.find(v287_hash); name != forced_shader_names.end())
         {
            forced_shader_names.emplace(v281_hash, name->second);
         }
      }
#endif

      // Borderless is required: losing fullscreen focus closes the game. As in the other dgVoodoo mods, "force_borderless" also
      // covers leaving fullscreen, so the window can't come back with a title bar.
      prevent_fullscreen_state = true;
      force_borderless = true;

      // HDR: no tonemap and every target RGBA8, so what the scene keeps above 1 is the signal
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;

      // Indirect, by writer ("apply_pixel_shaders"): dgVoodoo's own creation formats must stay. The back buffer is mirrored at its first
      // material draw; the chain then carries the post passes that read it.
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      enable_indirect_texture_format_upgrades = true;
      texture_format_upgrades_on_creation = false;
      enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectAndIndirectDependencies;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_typeless, // dgVoodoo's D3D9 A8R8G8B8 surfaces
      };
      // "No1Px": dgVoodoo fills unused SRV slots with 1x1 placeholders, which pass the aspect filter
      // "CustomSize": the bloom targets (see "OnInitSwapchain")
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px | (uint32_t)TextureFormatUpgrades2DSizeFilters::CustomSize;

      // The upscalers' mip bias (see "OnPresent") reaches only upgraded samplers. AF16x, as in the other dgVoodoo mods;
      // "force_upgrade_linear_samplers" also gives the trilinear ones the bias (Core rewrites only anisotropic samplers otherwise, TW2).
      enable_samplers_upgrade = true; // Read at boot only: it can't change after device creation
      samplers_upgrade_mode = 4;
      force_upgrade_linear_samplers = true;
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      ExeFixes::FrameRate::Uninstall();
      KungFuPanda::SetEvents(false);
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   return TRUE;
}
