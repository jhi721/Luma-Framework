#define GAME_RESIDENT_EVIL_HD_REMASTERS 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 1
// Outside DEVELOPMENT only this define makes "original_draw_dispatch_func" non-null (the inner clip is drawn, then antialiased; the
// scene's draws run again with the motion vector shaders)
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// Core's "SceneMotionVectors" reads the shaders from the patch context
#define LUMA_PATCH_BYTECODE_SYNC 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// A "Super Resolution" choice next to the SR bridge's DLSS, FSR and XeSS, drawn in process on any GPU
#define ENABLE_LUMA_TAA 1
// SMAA on the inner 4:3 frame after its clip, in place of the game's FXAA options (RE4 2005's)
#define ENABLE_SMAA 1
// RCAS on the antialiased inner frame, after SMAA or the upscaler
#define ENABLE_RCAS 1
// SMAA's area texture without the U-shape smoothing (see "SMAA_AreaTex_SharpU.h")
#define SMAA_SMOOTH_U_SHAPES 0

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\patched_draws.h" // "PatchedDraws::WriteDynamicConstants"
#include "MotionVectorPatches.h"

// Resident Evil 0 HD (re0hd.exe) and Resident Evil HD Remaster (bhd.exe) in one addon, the game picked by its exe in "DllMain". Both are
// x86 MT Framework on D3D9, run through dgVoodoo (D3D9 -> D3D11), and share most of their post process shaders byte for byte.
// HDR (dgVoodoo 2.87.6): the inner frame and the output sized canvas become fp16; the inner clips and the color correct keep what goes
// above 1 ("InnerClip_*", "ColorCorrect_*"), the outer clips are the display map ("OuterClip_*", "Includes/DisplayMap.hlsl").
// The GUI then blends onto the gamma canvas as vanilla (UI_DRAW_TYPE 2).

// Both engines render the 3D scene at a fixed size, whatever the output: RE1 1920x1440 (the "scr\Scene" resource), RE0 a 1920x1440 rect
// in a 2400x1536 target (exe tables). The engine is patched to size it itself, so the viewports, post buffers and CBScreen constants
// follow; the pre-rendered backgrounds stay 1920x1440 assets, stretched to the viewport.
namespace InternalResolution
{
   constexpr uint32_t VANILLA_HEIGHT = 1440;

   // The patched scene size (0 when vanilla) and the patched sites, for the MCP
   static uint32_t scene_width = 0;
   static uint32_t scene_height = 0;
   static uint32_t patched_sites = 0;
   // The scene's color and depth target, vanilla or patched: RE0's is bigger than its scene rect
   static uint32_t scene_target_width = 0;
   static uint32_t scene_target_height = 0;

   // RE1 rSceneTexture::load (0x8CF201): the scene target set is created from these two loads, right after the XFS read
   constexpr std::array<System::BytePattern, 24> RE1_SCENE_SIZE_SIGNATURE = {
      0x8B, 0x86, 0x10, 0x01, 0x00, 0x00,  // mov eax, [esi + 110h] (mClearColor)
      0x8B, 0x8E, 0x14, 0x01, 0x00, 0x00,  // mov ecx, [esi + 114h] (the target set)
      0x8B, 0xBE, 0x00, 0x01, 0x00, 0x00,  // mov edi, [esi + 100h] (mHeight, patched to "mov edi, imm32")
      0x8B, 0x9E, 0xFC, 0x00, 0x00, 0x00}; // mov ebx, [esi + 0FCh] (mWidth, patched to "mov ebx, imm32; nop; nop")
   constexpr size_t RE1_SCENE_SIZE_OFFSET = 12;
   // RE1 background albedo target (0x4F48C0), rendered by uScrDisp and sampled by the materials
   constexpr std::array<System::BytePattern, 20> RE1_BACKGROUND_ALBEDO_SIGNATURE = {
      0x6A, 0x00,                   // push 0
      0x6A, 0x28,                   // push 28h (format)
      0x6A, 0x01,                   // push 1 (mips)
      0x68, 0xA0, 0x05, 0x00, 0x00, // push 5A0h (height)
      0x68, 0x80, 0x07, 0x00, 0x00, // push 780h (width)
      0x6A, 0x01,                   // push 1
      0x8B, 0xCF};                  // mov ecx, edi
   constexpr size_t RE1_BACKGROUND_ALBEDO_HEIGHT_OFFSET = 7;
   constexpr size_t RE1_BACKGROUND_ALBEDO_WIDTH_OFFSET = 12;

   // RE0 scene size getter (0x625610, thiscall, mode always 1 on PC): returns the 2400x1536 floats the scene target, depth, the two
   // other targets and the post buffers are sized from, once at "aStartup"
   constexpr std::array<System::BytePattern, 21> RE0_SCENE_SIZE_GETTER_SIGNATURE = {
      0x83, 0x7C, 0x24, 0x04, 0x01,                             // cmp dword ptr [esp + 4], 1
      0xB8, System::ANY, System::ANY, System::ANY, System::ANY, // mov eax, mode 1 floats
      0xB9, System::ANY, System::ANY, System::ANY, System::ANY, // mov ecx, mode 0 floats
      0x0F, 0x45, 0xC1,                                         // cmovne eax, ecx
      0xC2, 0x04, 0x00};                                        // ret 4
   constexpr size_t RE0_SCENE_SIZE_ADDRESS_OFFSET = 6;
   // RE0 scene region (0x626344): the viewport rect inside the scene target, read from table A (one size per background size preset) on
   // every room load. Table A itself stays: the background UVs and scroll read it in background texels
   constexpr std::array<System::BytePattern, 24> RE0_REGION_SIGNATURE = {
      0x8B, 0x04, 0xF5, System::ANY, System::ANY, System::ANY, System::ANY, // mov eax, [esi * 8 + table A]
      0x89, 0x44, 0x24, 0x08,                                               // mov [esp + 8], eax
      0x8B, 0x04, 0xF5, System::ANY, System::ANY, System::ANY, System::ANY, // mov eax, [esi * 8 + table A + 4]
      0xF3, 0x0F, 0x2C, 0x4C, 0x24, 0x08};                                  // cvttss2si ecx, [esp + 8]
   constexpr size_t RE0_REGION_WIDTH_DISP_OFFSET = 3;
   constexpr size_t RE0_REGION_HEIGHT_DISP_OFFSET = 14;
   constexpr size_t RE0_REGION_TABLE_FLOATS = 16;

   struct CallSite
   {
      std::span<const System::BytePattern> signature;
      size_t call_offset;
   };
   // RE0 mirror calls to the scene size getter that divide table A by it (0x636ECF / 0x636FA7): they keep the vanilla size, so region / target
   // stays the vanilla ratio. The movie backgrounds' calls (0x6407EB..0x640A37) keep the scaled size: their movie is drawn with UVs = the
   // scaled scene region / the movie size, so the target / table A scale they read it back with has to grow with it.
   constexpr std::array<System::BytePattern, 21> RE0_MIRROR_WIDTH_SIGNATURE = {
      0xFF, 0x74, 0x24, 0x30, 0xE8, System::ANY, System::ANY, System::ANY, System::ANY, 0xF3, 0x0F, 0x10, 0x05, System::ANY, System::ANY, System::ANY, System::ANY,
      0xF3, 0x0F, 0x5E, 0x00};
   constexpr std::array<System::BytePattern, 22> RE0_MIRROR_HEIGHT_SIGNATURE = {
      0xFF, 0x74, 0x24, 0x30, 0xE8, System::ANY, System::ANY, System::ANY, System::ANY, 0xF3, 0x0F, 0x10, 0x05, System::ANY, System::ANY, System::ANY, System::ANY,
      0xF3, 0x0F, 0x5E, 0x40, 0x04};
   constexpr std::array<CallSite, 2> RE0_RATIO_CALL_SITES = {{
      {RE0_MIRROR_WIDTH_SIGNATURE, 4},
      {RE0_MIRROR_HEIGHT_SIGNATURE, 4},
   }};

   // RE0 scene composite (0x63C927, in the background function 0x63B620): draws the camera target to the screen with UVs = vanilla pixels (table A,
   // mBaseOffset) / the target's size (texture + 20h: width | height << 16). The texture pointer at [esp + 10h] is only read for that size from here on
   constexpr std::array<System::BytePattern, 15> RE0_COMPOSITE_SIGNATURE = {
      0x8B, 0x4C, 0x24, 0x28,                                   // mov ecx, [esp + 28h]
      0xE8, System::ANY, System::ANY, System::ANY, System::ANY, // call the mode getter (0x67BD40)
      0x50, 0x6A, 0x00, 0x8B, 0xCF, 0xE8};                      // push eax; push 0; mov ecx, edi; call (table A getter)
   constexpr size_t RE0_COMPOSITE_CALL_OFFSET = 4;
   constexpr std::array<uint8_t, 6> RE0_MODE_GETTER_CODE = {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3}; // mov eax, 1; ret

   static float re0_vanilla_scene_size[2] = {};
   static float re0_scaled_region_sizes[RE0_REGION_TABLE_FLOATS] = {};
   struct EngineTextureSize
   {
      uint8_t unused[0x20];
      uint32_t packed_size;
   };
   static EngineTextureSize re0_vanilla_target = {};

   // Stands in for the RE0 scene size getter (thiscall with one stack argument: "__fastcall" pops it the same way)
   static const float* __fastcall GetVanillaSceneSize(void* /*this*/, void* /*edx*/, int /*mode*/)
   {
      return re0_vanilla_scene_size;
   }

   // Replaces the composite's "mov ecx, [esp + 28h]; call mode getter": points its texture at the vanilla size, so vanilla pixels / vanilla size = the same
   // UVs in the scaled target. The offsets are the caller's plus the return address
   static __declspec(naked) void UseVanillaTargetSize()
   {
      __asm {
         mov dword ptr [esp + 14h], offset re0_vanilla_target
         mov ecx, dword ptr [esp + 2Ch]
         mov eax, 1
         ret
      }
   }

   static std::byte* FindUnique(std::span<const System::BytePattern> signature, const char* name)
   {
      const std::vector<std::byte*> matches = System::ScanModuleForPattern(signature);
      if (matches.size() == 1)
         return matches[0];
      reshade::log::message(reshade::log::level::warning, std::format("[Resident Evil HD Remasters] Internal resolution: \"{}\" matched {} times, the game stays at 1920x1440", name, matches.size()).c_str());
      return nullptr;
   }

   static std::byte* GetCallTarget(std::byte* call)
   {
      int32_t relative;
      std::memcpy(&relative, call + 1, sizeof(relative));
      return call + 5 + relative;
   }

   static void PatchCallTarget(std::byte* call, const void* target)
   {
      const int32_t relative = int32_t(reinterpret_cast<intptr_t>(target) - reinterpret_cast<intptr_t>(call + 5));
      System::PatchMemory(call + 1, &relative, sizeof(relative), System::PatchMemoryType::Code);
   }

   // The scene height follows the primary display's (the game runs borderless on it), 4:3 like the engine's composite; never below vanilla.
   // Applied before the game creates its scene ("aStartup" / the boot state run after the D3D device exists, which loads this addon).
   // ponytail: primary display only; a window on another display or smaller than it still renders at the primary display's height.
   static void Raise(bool is_re0)
   {
      scene_target_width = (is_re0 ? 2400 : 1920);
      scene_target_height = (is_re0 ? 1536 : VANILLA_HEIGHT);
      DEVMODEW display_mode = {.dmSize = sizeof(DEVMODEW)};
      if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &display_mode) || display_mode.dmPelsHeight <= VANILLA_HEIGHT)
         return;
      const uint32_t height = display_mode.dmPelsHeight & ~3u;
      const uint32_t width = ((height * 4 / 3) + 3) & ~3u;

      if (is_re0)
      {
         std::byte* const getter = FindUnique(RE0_SCENE_SIZE_GETTER_SIGNATURE, "scene size getter");
         std::byte* const region = FindUnique(RE0_REGION_SIGNATURE, "scene region");
         std::byte* const composite = FindUnique(RE0_COMPOSITE_SIGNATURE, "scene composite");
         if (getter == nullptr || region == nullptr || composite == nullptr)
            return;
         if (std::memcmp(GetCallTarget(composite + RE0_COMPOSITE_CALL_OFFSET), RE0_MODE_GETTER_CODE.data(), RE0_MODE_GETTER_CODE.size()) != 0)
         {
            reshade::log::message(reshade::log::level::warning, "[Resident Evil HD Remasters] Internal resolution: the scene composite calls another mode getter, the game stays at 1920x1440");
            return;
         }
         std::array<std::byte*, RE0_RATIO_CALL_SITES.size()> calls = {};
         for (size_t i = 0; i < calls.size(); i++)
         {
            std::byte* const site = FindUnique(RE0_RATIO_CALL_SITES[i].signature, "scene size ratio call");
            if (site == nullptr)
               return;
            calls[i] = site + RE0_RATIO_CALL_SITES[i].call_offset;
            if (GetCallTarget(calls[i]) != getter)
            {
               reshade::log::message(reshade::log::level::warning, "[Resident Evil HD Remasters] Internal resolution: a scene size ratio call has another target, the game stays at 1920x1440");
               return;
            }
         }
         // The code's absolute float addresses (unaligned imm32)
         const auto read_address = [](const std::byte* code)
         {
            float* address;
            std::memcpy(&address, code, sizeof(address));
            return address;
         };
         float* const scene_size = read_address(getter + RE0_SCENE_SIZE_ADDRESS_OFFSET);
         float* const region_table = read_address(region + RE0_REGION_WIDTH_DISP_OFFSET);
         float* const region_table_height = read_address(region + RE0_REGION_HEIGHT_DISP_OFFSET);
         if (region_table_height != region_table + 1)
            return;
         // The exe will call into this module and read its table: keep it loaded even if ReShade unloads the addon
         HMODULE self;
         if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&GetVanillaSceneSize), &self))
            return;

         const float scale = float(height) / float(VANILLA_HEIGHT);
         re0_vanilla_scene_size[0] = scene_size[0];
         re0_vanilla_scene_size[1] = scene_size[1];
         for (size_t i = 0; i < RE0_REGION_TABLE_FLOATS; i++)
         {
            re0_scaled_region_sizes[i] = std::floor(region_table[i] * scale);
         }
         const float scaled_scene_size[2] = {std::ceil(scene_size[0] * scale), std::ceil(scene_size[1] * scale)};
         System::PatchMemory(scene_size, scaled_scene_size, sizeof(scaled_scene_size), System::PatchMemoryType::Data);
         const float* const scaled_region_width = re0_scaled_region_sizes;
         const float* const scaled_region_height = re0_scaled_region_sizes + 1;
         System::PatchMemory(region + RE0_REGION_WIDTH_DISP_OFFSET, &scaled_region_width, sizeof(scaled_region_width), System::PatchMemoryType::Code);
         System::PatchMemory(region + RE0_REGION_HEIGHT_DISP_OFFSET, &scaled_region_height, sizeof(scaled_region_height), System::PatchMemoryType::Code);
         for (std::byte* call : calls)
         {
            PatchCallTarget(call, reinterpret_cast<const void*>(&GetVanillaSceneSize));
         }
         re0_vanilla_target.packed_size = uint32_t(re0_vanilla_scene_size[0]) | (uint32_t(re0_vanilla_scene_size[1]) << 16);
         // "mov ecx, [esp + 28h]" (4 bytes) and the call become "call UseVanillaTargetSize" and 4 nops
         constexpr std::array<uint8_t, 9> composite_code = {0xE8, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
         System::PatchMemory(composite, composite_code.data(), composite_code.size(), System::PatchMemoryType::Code);
         PatchCallTarget(composite, reinterpret_cast<const void*>(&UseVanillaTargetSize));
         // The 4:3 preset (table A's first pair)
         scene_target_width = uint32_t(scaled_scene_size[0]);
         scene_target_height = uint32_t(scaled_scene_size[1]);
         scene_width = uint32_t(re0_scaled_region_sizes[0]);
         scene_height = uint32_t(re0_scaled_region_sizes[1]);
         patched_sites = uint32_t(4 + calls.size());
      }
      else
      {
         std::byte* const scene = FindUnique(RE1_SCENE_SIZE_SIGNATURE, "rSceneTexture::load");
         std::byte* const albedo = FindUnique(RE1_BACKGROUND_ALBEDO_SIGNATURE, "background albedo target");
         if (scene == nullptr || albedo == nullptr)
            return;
         std::array<uint8_t, 12> scene_size_code = {0xBF, 0, 0, 0, 0, 0xBB, 0, 0, 0, 0, 0x90, 0x90}; // mov edi, height; mov ebx, width; nop; nop
         std::memcpy(&scene_size_code[1], &height, sizeof(height));
         std::memcpy(&scene_size_code[6], &width, sizeof(width));
         System::PatchMemory(scene + RE1_SCENE_SIZE_OFFSET, scene_size_code.data(), scene_size_code.size(), System::PatchMemoryType::Code);
         System::PatchMemory(albedo + RE1_BACKGROUND_ALBEDO_HEIGHT_OFFSET, &height, sizeof(height), System::PatchMemoryType::Code);
         System::PatchMemory(albedo + RE1_BACKGROUND_ALBEDO_WIDTH_OFFSET, &width, sizeof(width), System::PatchMemoryType::Code);
         scene_width = width;
         scene_height = height;
         scene_target_width = width;
         scene_target_height = height;
         patched_sites = 3;
      }
      reshade::log::message(reshade::log::level::info, std::format("[Resident Evil HD Remasters] Internal resolution: 3D scene at {}x{}", scene_width, scene_height).c_str());
   }
} // namespace InternalResolution

// Every hash below is a dgVoodoo translation: 2.87.6 (ps_5_0) first, then its 2.81.3 twin (ps_4_0, the Linux zip), same blob and
// layout (offline hash maps of both builds).
// The inner clips with a sqrt encoded output: 0x895EBA03 with FXAA3 / FXAA3HQ, 0x51E96FED with FXAA / off.
// 0xEEBC44D8 writes linear and was never seen live: left out.
const ShaderHashesList shader_hashes_InnerClip = {.pixel_shaders = {0x895EBA03, 0x51E96FED, 0x405009A5, 0xE619D68A}};
// The color corrects ("ColorCorrect_*"), Fusion Fix's DisableColorCorrection one included
const ShaderHashesList shader_hashes_ColorCorrect = {.pixel_shaders = {0x8135A5F0, 0x615FD6D7, 0x3FA2FDB7, 0xDB5FC394, 0x5D1026C7, 0x1636CA25}};
// The game's AA passes, one after each clip (inner and outer): FXAA, FXAA3, FXAA3HQ
const ShaderHashesList shader_hashes_FXAA = {.pixel_shaders = {0xB9AE1179, 0x6D2DDE03, 0x9CA3B6D3, 0x2448682D, 0xB5B8FBA8, 0x901D3BE5}};
// The pre-rendered background + its depth (oDepth) into the depth prepass' target (VS 0xF78A5D7E), the scene's first draw: the scene
// opens there, and its depth target is bound. Then Fusion Fix's DisableFog replacements: RE1 (2026-09-28 release) depth 0 and no
// texture read, RE0 (2026-02-22 release) the depth kept and a zero packed depth color.
const ShaderHashesList shader_hashes_SceneStart = {.pixel_shaders = {0x4DC72DAC, 0x66788BBF, 0xB17C0C47, 0xD8A1A8A2, 0x914CB78A, 0x31D31C67}};
// The scene draws twice into the same depth (live 2026-12-12, trace "re1_sr_impl_open"): a depth prepass into a packed depth color
// target (the background above, the opaque draws), then the color pass into the scene color (cleared, the background's depth again
// with ALWAYS through 0xBA9A4E05, VS 0xDAAEA92D, no color write; its color through 0x19724B2E, VS 0x6FC8C532, depth off; the
// materials, the effects). The prepass target takes more draws after the color pass (0x5B194390, VS 0x0B4DBBD4 / 0x93152770).
// These screen quads take the scene's jitter by their patched vertex shader. 0x80DF340D and 0x1D5F5634: the other background passes
// of the offline map, never seen live.
const ShaderHashesList shader_hashes_Background = {.pixel_shaders = {0x4DC72DAC, 0x66788BBF, 0xB17C0C47, 0xBA9A4E05, 0x19724B2E, 0x80DF340D, 0x1D5F5634,
                                                      0xD8A1A8A2, 0x914CB78A, 0x31D31C67, 0x3CBED209, 0x53C2B34A, 0xA7C92D30, 0x9737C73D}};
// The bloom bright pass, the first post pass: the scene ends there and the upscaler runs. It reads a copy of the scene color the game
// takes right before it (CopyResource), which the upscaled scene is published into.
const ShaderHashesList shader_hashes_BrightPass = {.pixel_shaders = {0x18E06B53, 0xBDCAFD58}};
// The GUI's quads, texture * vertex color, drawn onto the output sized canvas after the outer clip's AA:
// the map and inventory (0x1B4EBD7D Y'CbCr texture, 0x4358D1FD and 0x577D9436, also their 3D items) and the title menu's text and
// widgets (0xA1EE79D5, 0xC596027E, 0xBA693825). Not the title menu's eye background (0x8874F7AD) nor the movies.
const ShaderHashesList shader_hashes_GUI = {.pixel_shaders = {0x1B4EBD7D, 0x4358D1FD, 0x577D9436, 0xA1EE79D5, 0xC596027E, 0xBA693825,
                                               0x1469F696, 0x60314832, 0x65A9CC90, 0x79CB7CF8, 0xDEF4AD3B, 0x070D3C28}};

static bool g_smaa_enable = true;
static bool g_smaa_t2x = false;      // SMAA T2x: a two phase jitter and the previous frame, through the upscalers' motion vectors
static float g_rcas_sharpness = 0.f; // RCAS on the antialiased inner frame, 0 = off
static bool g_hide_ui = false;       // Session-only, never persisted: a stuck "on" would look like a broken GUI
#if DEVELOPMENT
static bool g_smaa_predication = true; // Off: plain SMAA ULTRA (the fallback without a readable scene depth)
static bool g_mv_enable = false;       // Motion vectors without an upscaler
static int g_mv_debug_view = MV_DEBUG_VIEW_OFF;
static bool g_sr_reactive_enable = true;
static float g_sr_reactive_scale = 2.f;      // The alpha blended draws' reactivity, scaled (Bayonetta's: the candle flames write <= 0.41)
static float g_sr_reactive_threshold = 0.5f; // Under it 0, over it 0.9 (Dead Space's); 0: the scaled reactivity, capped at 0.9
// Off: run 2 of the "tMatrixMap" vertex shaders reads this frame's map (no object motion from it, an A/B of the previous map's copy)
static bool g_mv_previous_matrix_map = true;
#else
constexpr bool g_smaa_predication = true;
constexpr bool g_mv_enable = false;
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 2.f;
constexpr float g_sr_reactive_threshold = 0.5f;
constexpr bool g_mv_previous_matrix_map = true;
#endif
// SMAA's resources and the reactive masks go after this many frames without a run (MEM-11)
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

using SceneMotionVectors::PixelShaderPatch;

struct ResidentEvilHDRemastersGameDeviceData final : public GameDeviceData
{
   // The inner clip's output, which SMAA reads while it writes the clip's target
   com_ptr<ID3D11Texture2D> scene_texture;
   com_ptr<ID3D11ShaderResourceView> scene_srv;
   com_ptr<ID3D11Buffer> smaa_metrics_buffer;
   uint32_t smaa_frame = 0; // The last frame SMAA ran, for "IDLE_RELEASE_FRAMES"
   // The scene depth (D24S8, single sample, readable) and its view, taken at the scene's start; unbound by the time the clip draws
   com_ptr<ID3D11Texture2D> scene_depth;
   com_ptr<ID3D11ShaderResourceView> scene_depth_srv;
   bool scene_depth_this_frame = false;
   // The inner frame's depth, cleared (see "OnClearDepthStencilView"): the scene starts at the first draw into it, which consumes it (on
   // the draw thread: dgVoodoo may present from another)
   com_ptr<ID3D11Resource> scene_depth_cleared;
   TextureViews smaa_predication;
#if DEVELOPMENT
   // Totals since the device was created, for the MCP
   uint32_t smaa_runs = 0;
   uint32_t smaa_predicated_runs = 0;
   uint32_t fxaa_copies = 0;
   uint32_t fxaa_copy_mismatches = 0; // FXAA left to run: its source and target differ in size or format
   uint32_t t2x_resolves = 0;
   uint32_t previous_matrix_map_copies = 0;
#endif

   // SMAA T2x (see "DrawSMAAOnScene"), set at present for the whole frame like "sr_active". The scene jitters only after a frame the
   // resolve ran. The phase is chosen when the scene opens, -1 if it didn't jitter.
   bool t2x_active = false;
   int t2x_phase = -1;
   SMAAT2xFrames t2x_frames;
   // RGB only: the upscaler's output and T2x's resolve go into targets whose alpha stays (the clip's FXAA edge metric, unknown use)
   com_ptr<ID3D11BlendState> rgb_blend_state;

   // ---- Motion vectors and jitter from patched shaders (Core's "SceneMotionVectors"; dgVoodoo's vc4 is the per-draw buffer) ----
   // DLSS, FSR and XeSS run in the x64 helper of Core's SR bridge (the game is 32-bit, see "SRBridge.h"), Luma TAA in process.
   // An upscaler is picked and hasn't failed, latched at present for the whole frame.
   bool sr_active = false;
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;
   // The upscalers' input: the scene decoded to linear ("Luma_REHD_SRGamma.hlsl")
   TextureViews sr_input;
   // FSR's, DLSS's and XeSS's 1x1 exposure ("Luma_REHD_SRExposure.hlsl"), written at the inner clip: 1 until the first clip
   TextureViews sr_exposure;
   // The upscaler's target: the bright pass' t0 (see "EndScene") and its views (a Texture2D one for the decode: dgVoodoo binds arrays),
   // null if it doesn't qualify
   com_ptr<ID3D11Resource> sr_target;
   com_ptr<ID3D11RenderTargetView> sr_target_rtv;
   com_ptr<ID3D11ShaderResourceView> sr_target_srv;
   // Motion vectors this frame (an upscaler, SMAA T2x or the DEV toggle, set at present) and their state machine. The fill reads the
   // scene depth through "scene_depth_srv".
   SceneMotionVectors::State mv;
   // The scene's viewport at its opening, from the target's top left corner: the whole target in RE1, the room's region in RE0 (its
   // 2400x1536 target holds rooms of several sizes). The jitter, the fill's camera motion and the upscalers work in it.
   uint2 scene_viewport = {};
   // The upscaler drew the last frame: only then the scene jitters for it (frames it skips would reach the screen jittered)
   bool mv_jitter_allowed = false;
   // The fill wrote this frame's motion vectors (T2x reads them at the inner clip); reset at present
   bool mv_filled = false;
   float sr_vert_fov = 1.0471976f; // FSR's vertical FOV (radians): the last camera's, 60 degrees until one is seen
   // The upscalers' near and far: the last camera's with a usable projection, Core's defaults until one is seen
   float sr_near_plane = SR::SuperResolutionImpl::DrawData{}.near_plane;
   float sr_far_plane = SR::SuperResolutionImpl::DrawData{}.far_plane;
   // "tMatrixMap" (VS t0: R32G32B32A32_FLOAT, written once per frame by the CPU before the shadow maps), seen at this frame's scene
   // draws, and its copy taken at the scene end: last frame's map, which run 2 of the next frame's draws reads at t64
   // ("layout.previous_resources_slot"), with the frame index it was copied at
   com_ptr<ID3D11Texture2D> matrix_map;
   com_ptr<ID3D11ShaderResourceView> matrix_map_srv;
   bool matrix_map_this_frame = false;
   TextureViews previous_matrix_map;
   uint32_t previous_matrix_map_frame = 0;
};

class ResidentEvilHDRemastersGame final : public Game
{
   const bool is_re0;

   static ResidentEvilHDRemastersGameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<ResidentEvilHDRemastersGameDeviceData*>(device_data.game);
   }

   // Copies the render target into "scene_texture", recreated on a size or format change. False if it couldn't.
   static bool SnapshotScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ResidentEvilHDRemastersGameDeviceData* gd, ID3D11RenderTargetView* rtv)
   {
      com_ptr<ID3D11Resource> resource;
      rtv->GetResource(&resource);
      com_ptr<ID3D11Texture2D> target;
      if (FAILED(resource->QueryInterface(&target)))
         return false;
      D3D11_TEXTURE2D_DESC target_desc;
      target->GetDesc(&target_desc);
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      rtv->GetDesc(&rtv_desc);
      if (!EnsureFrameCopy(native_device, target_desc, rtv_desc.Format, std::addressof(gd->scene_texture), std::addressof(gd->scene_srv)))
         return false;
      native_device_context->CopySubresourceRegion(gd->scene_texture.get(), 0, 0, 0, 0, target.get(), 0, nullptr);
      return true;
   }

   // SMAA ULTRA on the snapshot, written back into its target, predicated by the scene depth's edges ("Luma_REHD_DepthEdges.hlsl")
   static void DrawSMAAOnScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11RenderTargetView* target_rtv)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!HasSMAAShaders(device_data))
         return;
      const uint2 size = GetViewTextureSize(gd.scene_srv.get());
      gd.smaa_frame = cb_luma_global_settings.FrameIndex;

      // Scale and mask fall back together: 2 with a null mask raises the threshold frame wide
      auto* const predication_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("REHD Depth Edges CS"));
      const bool predication = g_smaa_predication && predication_shader && gd.scene_depth_this_frame && GetViewTextureSize(gd.scene_depth_srv.get()) == size &&
                               EnsureTextureViews(native_device, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.smaa_predication);

      // SMAA T2x: SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the clip's
      // target. It needs this frame's motion vectors from the fill, at the clip's size (the inner frame is the scene's size: only
      // screen aligned bloom passes run between the scene end and the clip). Without them this frame is 1x and the next one doesn't
      // jitter. Borderlands 2's.
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("REHD SMAA T2x Blending Weight Calculation PS"));
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("REHD SMAA T2x Neighborhood Blending PS"));
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("REHD SMAA T2x Resolve PS"));
      bool t2x = gd.t2x_active && gd.mv_filled && gd.mv.srv && gd.rgb_blend_state && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps && copy_vs && GetViewTextureSize(gd.mv.srv.get()) == size;
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      bool t2x_history = gd.t2x_frames.HasHistory(frame_index);
      if (t2x)
      {
         t2x = gd.t2x_frames.Ensure(native_device, size, &t2x_history);
      }
      // T2x's subsample indices for the jitter phase (see "OpenScene"), 0 for 1x
      const float subsample_indices = SMAAT2xFrames::SubsampleIndices(t2x ? gd.t2x_phase : -1);
      const CB::SmaaMetrics metrics = {
         .rt_metrics = {1.f / float(size.x), 1.f / float(size.y), float(size.x), float(size.y)},
         .predication = {(predication ? 2.f : 1.f), 0.f, 0.f, 0.f},
         .subsample_indices = {subsample_indices, subsample_indices, subsample_indices, 0.f},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.smaa_metrics_buffer), &metrics, sizeof(metrics)))
         return;

      if (predication)
      {
         // Unbind the targets: D3D11 nulls the view of a depth that is still bound as the DSV, and the mask reads all 0
         ComPtr<ID3D11RenderTargetView> bound_rtv;
         ComPtr<ID3D11DepthStencilView> bound_dsv;
         native_device_context->OMGetRenderTargets(1, bound_rtv.put(), bound_dsv.put());
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         ID3D11ShaderResourceView* const srv = gd.scene_depth_srv.get();
         ID3D11UnorderedAccessView* const uav = gd.smaa_predication.uav.get();
         native_device_context->CSSetShaderResources(0, 1, &srv);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
         native_device_context->CSSetShader(predication_shader, nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         ID3D11ShaderResourceView* const null_srv = nullptr;
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         native_device_context->CSSetShaderResources(0, 1, &null_srv);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
         ID3D11RenderTargetView* const rtv = bound_rtv.get();
         native_device_context->OMSetRenderTargets(1, &rtv, bound_dsv.get());
      }
#if DEVELOPMENT
      gd.smaa_runs++;
      gd.smaa_predicated_runs += (predication ? 1 : 0);
#endif

      // Writing the target is safe: the chain samples the snapshot, never the target itself
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = gd.mv.srv.get()};
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames.rtvs[frame_index & 1].get() : target_rtv), gd.scene_srv.get(), gd.scene_srv.get(),
         (predication ? gd.smaa_predication.srv.get() : nullptr), gd.smaa_metrics_buffer.get(), (t2x ? &t2x_passes : nullptr));
      if (!t2x)
         return;
      // The resolve reads the metrics at b1 too (DrawSMAA restored the game's), and keeps the clip's alpha
      DrawStateStack<DrawStateStackType::FullGraphics> resolve_state;
      resolve_state.Cache(native_device_context, device_data.uav_max_count);
      ID3D11Buffer* const metrics_buffer = gd.smaa_metrics_buffer.get();
      native_device_context->PSSetConstantBuffers(1, 1, &metrics_buffer);
      gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, gd.mv.srv.get(), target_rtv, size, gd.rgb_blend_state.get(), t2x_history, frame_index);
      resolve_state.Restore(native_device_context);
#if DEVELOPMENT
      gd.t2x_resolves++;
#endif
   }

   // The game's FXAA pass as a plain copy of its source into its target: the passes ping-pong targets, so skipping it would leave the
   // next pass a stale target. False if the two differ (the pass then runs as vanilla).
   static bool CopyInsteadOfFXAA(ID3D11DeviceContext* native_device_context)
   {
      ComPtr<ID3D11ShaderResourceView> source_srv;
      native_device_context->PSGetShaderResources(0, 1, source_srv.put());
      ComPtr<ID3D11RenderTargetView> target_rtv;
      native_device_context->OMGetRenderTargets(1, target_rtv.put(), nullptr);
      if (!source_srv || !target_rtv)
         return false;
      ComPtr<ID3D11Resource> source;
      source_srv->GetResource(source.put());
      ComPtr<ID3D11Resource> target;
      target_rtv->GetResource(target.put());
      ComPtr<ID3D11Texture2D> source_texture;
      ComPtr<ID3D11Texture2D> target_texture;
      if (FAILED(source->QueryInterface(source_texture.put())) || FAILED(target->QueryInterface(target_texture.put())))
         return false;
      D3D11_TEXTURE2D_DESC source_desc;
      source_texture->GetDesc(&source_desc);
      D3D11_TEXTURE2D_DESC target_desc;
      target_texture->GetDesc(&target_desc);
      if (source_desc.Width != target_desc.Width || source_desc.Height != target_desc.Height || source_desc.Format != target_desc.Format || source_desc.SampleDesc.Count != target_desc.SampleDesc.Count)
         return false;
      // Only the pixels the pass covers: the inventory's item view runs the outer chain in a sub viewport over the inventory UI
      // already drawn into the same target (RE1: 1704x936 at 606.5, 336.5 at 4K, dgVoodoo half pixel)
      D3D11_VIEWPORT viewport;
      UINT viewport_count = 1;
      native_device_context->RSGetViewports(&viewport_count, &viewport);
      if (viewport_count == 0)
         return false;
      // Pixel i is covered when its center i + 0.5 lies in [x, x + width)
      const auto pixel_edge = [](float start, UINT size)
      { return UINT(std::clamp(std::ceil(start - 0.5f), 0.f, float(size))); };
      const D3D11_BOX box = {
         .left = pixel_edge(viewport.TopLeftX, source_desc.Width),
         .top = pixel_edge(viewport.TopLeftY, source_desc.Height),
         .front = 0,
         .right = pixel_edge(viewport.TopLeftX + viewport.Width, source_desc.Width),
         .bottom = pixel_edge(viewport.TopLeftY + viewport.Height, source_desc.Height),
         .back = 1,
      };
      if (box.left < box.right && box.top < box.bottom)
      {
         native_device_context->CopySubresourceRegion(target_texture.get(), 0, box.left, box.top, 0, source_texture.get(), 0, &box);
      }
      return true;
   }

   // The game's motion vector state for Core's buffer and bind events, null before the device data exists
   static SceneMotionVectors::State* GetSceneMotionVectors(reshade::api::device* device)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      return ((device_data && device_data->game) ? &GetGameDeviceData(*device_data).mv : nullptr);
   }

   // The depth and camera motion fill ("Luma_REHD_MotionVectorFill.hlsl"), with the reactive masks if "write_reactive". The caller
   // caches and restores the state. False if it didn't run.
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_reactive, bool last_fill)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("REHD Motion Vector Fill CS"));
      if (!fill_shader || !gd.mv.uav || !gd.mv.device_depth_uav || !gd.mv.camera || !gd.scene_depth_srv)
         return false;
      CB::MotionVectorFillConstants constants = {
         .jitter_ndc = {gd.mv.jitter_ndc[0], gd.mv.jitter_ndc[1]},
         .reactive_scale = g_sr_reactive_scale,
         .reactive_threshold = g_sr_reactive_threshold,
         .reactive_enabled = (write_reactive ? 1.f : 0.f),
         .viewport_size = {float(gd.scene_viewport.x), float(gd.scene_viewport.y)},
         .to_target_uv = (last_fill ? 1.f : 0.f),
      };
      for (int i = 0; i < 16; i++)
      {
         constants.reprojection.GetData()[i] = float(gd.mv.reprojection.GetData()[i]);
      }
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.mv.fill_buffer), &constants, sizeof(constants)))
         return false;
      // The depth and the motion vectors may be bound as targets (an SRV of a bound depth reads as null)
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      ID3D11Buffer* const buffer = gd.mv.fill_buffer.get();
      ID3D11ShaderResourceView* const srvs[2] = {gd.scene_depth_srv.get(), (write_reactive ? gd.mv.reactive_target_srv.get() : nullptr)};
      ID3D11UnorderedAccessView* const uavs[4] = {gd.mv.uav.get(), gd.mv.device_depth_uav.get(), (write_reactive ? gd.mv.reactive_uav.get() : nullptr), (write_reactive ? gd.mv.transparency_uav.get() : nullptr)};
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
      if (write_reactive)
      {
         gd.mv.sr_reactive_frame = cb_luma_global_settings.FrameIndex;
      }
      return true;
   }

   // What "SceneMotionVectors" asks of the game
   struct MotionVectorGame
   {
      static constexpr const char* log_tag = "REHD";
      static constexpr MotionVectorPatch::Layout layout = MotionVectorPatches::layout;
      static constexpr auto cameras = MotionVectorPatches::cameras;
      static constexpr auto tie_break_rows = MotionVectorPatches::tie_break_rows;
      static constexpr auto frame_camera = MotionVectorPatches::frame_camera;
      // The depth prepass' packed depth target comes first (see "shader_hashes_Background"), the scene color second
      static constexpr bool second_scene_color = true;
      // RE0 draws a pass between them, into another target with the scene depth (read by the scene color's materials, live 2026-12-13):
      // the scene color is the last one
      static constexpr bool latest_second_scene_color = true;
      static constexpr bool second_scene_reactive = true;
      static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)] = {"MV PS", "MV PS (mask)", "MV PS (mask)", "MV PS (blended)", "MV PS (blended, mask)", "", "", ""};
      // Only the alpha blended draws without a previous frame match (particles: their motion is unknown) and the draws the motion
      // vector path refuses (additive) may write the reactive mask
      static constexpr PixelShaderPatch blended_mask_patch = PixelShaderPatch::GAME_0;

      // The scene's targets: RGBA8 (sqrt encoded S) as dgVoodoo creates them, fp16 once upgraded; single sample, with a shader resource
      // view (the upscaler reads the scene color)
      static bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& rtv_desc, const D3D11_TEXTURE2D_DESC& color_desc)
      {
         const bool format = rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || rtv_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || rtv_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
         return format && color_desc.SampleDesc.Count == 1 && (color_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
      }

      // The upscalers that read the reactive mask: FSR, Luma TAA and XeSS (its responsive pixel mask; DLSS's current presets ignore it,
      // DLSS-Best-Practices TRN-2)
      static bool ReactiveMaskUsed(const DeviceData& device_data)
      {
         return g_sr_reactive_enable && static_cast<const ResidentEvilHDRemastersGameDeviceData*>(device_data.game)->sr_active &&
                (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA || device_data.sr_type == SR::Type::XeSS);
      }

      static bool MaskUnmatchedBlended(DeviceData& device_data)
      {
         return ReactiveMaskUsed(device_data);
      }

      static bool CanFill(DeviceData& device_data)
      {
         return GetGameDeviceData(device_data).scene_depth_srv && HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("REHD Motion Vector Fill CS"));
      }

      // The effects blend over the background, which no motion vector draw wrote: its texels get their camera motion before the first
      // one blends over the fill's marker
      static void FillMarkersBeforeBlend(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
      {
         FillMotionVectors(native_device, native_device_context, device_data, /* write_reactive */ false, /* last_fill */ false);
      }

      // A game pixel shader's "patch", from the bytecode its shader object was created with; empty with "error" if it can't be patched
      static std::vector<uint8_t> PatchPixelShader(PixelShaderPatch patch, const uint8_t* code, size_t code_size, std::string* error)
      {
         switch (patch)
         {
         case PixelShaderPatch::MOTION_VECTORS:
            return MotionVectorPatch::PatchPixelShader(code, code_size, layout, error, /* targets_only */ true);
         case PixelShaderPatch::MASK_ALPHA:
         case PixelShaderPatch::MASK_ADDITIVE:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, layout, SceneMotionVectors::reactive_slot,
               (patch == PixelShaderPatch::MASK_ADDITIVE ? MotionVectorPatch::ReactiveMode::ADDITIVE : MotionVectorPatch::ReactiveMode::ALPHA), error);
         case PixelShaderPatch::BLENDED:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, layout, UINT32_MAX, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         case blended_mask_patch:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, layout, SceneMotionVectors::reactive_slot, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         }
         return {};
      }
   };

   // Opens the scene at the background pass into the depth prepass' target (see "shader_hashes_Background"): the scene depth (also the
   // fill's and SMAA's), last frame's camera and objects rolled over, and the jitter the whole scene draws with: the upscaler's, else
   // SMAA T2x's phase. The frame camera comes from the first scene draw reading fViewProj (Core's "ReadSceneDrawConstants").
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(1, &rtv, &dsv);
      if (!rtv || !dsv)
         return;
      com_ptr<ID3D11Resource> color_resource;
      rtv->GetResource(&color_resource);
      com_ptr<ID3D11Texture2D> color;
      if (FAILED(color_resource->QueryInterface(&color)))
         return;
      // The bound depth is "scene_depth" (taken at this draw, see "OnDrawOrDispatch")
      D3D11_TEXTURE2D_DESC depth_desc;
      gd.scene_depth->GetDesc(&depth_desc);
      D3D11_TEXTURE2D_DESC color_desc;
      color->GetDesc(&color_desc);
      if (color_desc.Width != depth_desc.Width || color_desc.Height != depth_desc.Height)
         return;
      // Halton (2, 3) over the upscaler's phase count; pixels to NDC (y up). None until the upscaler is ready (the bridge's helper
      // starting shows the scene as it is).
      const SR::InstanceData* sr_instance_data = (gd.sr_active ? device_data.GetSRInstanceData() : nullptr);
      if (sr_instance_data && !sr_implementations[device_data.sr_type]->IsReady(sr_instance_data))
      {
         sr_instance_data = nullptr;
      }
      std::array<float, 2> jitter = ((sr_instance_data && gd.mv_jitter_allowed) ? GetSRJitter(device_data, sr_instance_data) : std::array<float, 2>{});
      // SMAA T2x: its two phase jitter instead (see "SMAAT2xFrames::JitterShift"), once the last frame resolved
      gd.t2x_phase = gd.t2x_frames.Phase(gd.t2x_active, cb_luma_global_settings.FrameIndex);
      if (gd.t2x_phase >= 0)
      {
         const float shift = SMAAT2xFrames::JitterShift(gd.t2x_phase);
         jitter = {shift, shift};
      }
      UINT viewport_count = 1;
      D3D11_VIEWPORT viewport = {};
      native_device_context->RSGetViewports(&viewport_count, &viewport);
      gd.scene_viewport = {(std::min)(UINT(viewport.Width + 0.5f), depth_desc.Width), (std::min)(UINT(viewport.Height + 0.5f), depth_desc.Height)};
      // dgVoodoo offsets the viewport by D3D9's half pixel (0.5, 0.5)
      if (viewport_count == 0 || std::abs(viewport.TopLeftX) > 0.5f || std::abs(viewport.TopLeftY) > 0.5f || gd.scene_viewport.x == 0 || gd.scene_viewport.y == 0)
      {
         gd.scene_viewport = {depth_desc.Width, depth_desc.Height};
      }
      if (!SceneMotionVectors::BeginFrame(&gd.mv, native_device, native_device_context, dsv.get(), uint2{depth_desc.Width, depth_desc.Height}, jitter, &gd.scene_viewport))
      {
         gd.t2x_phase = -1;
      }
   }

   // The background quads with the scene's jitter: their patched vertex shader adds it, their pixel shaders stay the game's. Core's
   // "DrawWithJitter" without its depth test requirement (the color quad draws with depth off). False if it can't (the draw runs
   // untouched).
   static bool DrawBackgroundWithJitter(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash, const std::function<void()>& draw)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (gd.mv.jitter == std::array<float, 2>{} || !gd.mv.jitter_buffer)
         return false;
      const auto& vertex_shader = SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash);
      if (!vertex_shader.shader)
         return false;
      gd.mv.bound_states.BindPatchedShader(native_device_context, vertex_shader.shader.get(), &gd.mv.bound_vertex_shader, cmd_list_data.native_state_changes);
      SceneMotionVectors::BindJitter(native_device_context, &gd.mv);
      gd.mv.bound_states.RestoreGameShader(native_device_context, &gd.mv.bound_pixel_shader, cmd_list_data.native_state_changes);
      draw();
#if DEVELOPMENT
      gd.mv.stats.jitter_draws++;
#endif
      return true;
   }

   // FSR's (FIN-3/4), DLSS's (EXP-1; presets J and K read it, L and M keep their auto exposure, EXP-2) and XeSS's exposure instead of
   // their auto exposure; Luma TAA keeps its own
   static bool UsesSRExposure(SR::Type type)
   {
      return type == SR::Type::FSR || type == SR::Type::DLSS || type == SR::Type::XeSS;
   }

   // The upscalers' exposure ("sr_exposure"), at the inner clip: its CBHDRFactor.y (PS cb4) times the Exposure slider, read by the next upscale
   static void WriteSRExposure(ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const exposure_cs = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("REHD SR Exposure CS"));
      if (!exposure_cs || !gd.sr_exposure.uav)
         return;
      com_ptr<ID3D11Buffer> game_constants;
      native_device_context->PSGetConstantBuffers(4, 1, &game_constants);
      if (!game_constants)
         return;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaSettings);
      ID3D11Buffer* const constants = game_constants.get();
      native_device_context->CSSetConstantBuffers(4, 1, &constants);
      ID3D11UnorderedAccessView* const uav = gd.sr_exposure.uav.get();
      native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
      native_device_context->CSSetShader(exposure_cs, nullptr, 0);
      native_device_context->Dispatch(1, 1, 1);
      compute_state.Restore(native_device_context);
   }

   // DLAA, FSR, XeSS or Luma TAA on the jittered scene color ("sr_target", the scene's size), its depth (from the fill) and the motion
   // vectors; the result goes back into it, its alpha kept. False if it didn't draw (missing input, or the upscaler failed).
   // "reactive_mask": the fill wrote this scene's masks. RE4 2005's.
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool reactive_mask)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const decode_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("REHD SR Decode PS"));
      auto* const encode_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("REHD SR Encode PS"));
      if (!gd.mv.texture || !gd.mv.camera || !gd.mv.device_depth || !gd.sr_target_rtv || !gd.sr_target_srv || !gd.rgb_blend_state || !copy_vs || !decode_ps || !encode_ps)
         return false;
      // The upscalers' render and output: the scene's viewport (RE0's room region, top left), the depth and the motion vectors stay the
      // target's size (read from their top left corner)
      const uint2 size = gd.scene_viewport;
      const uint2 scene_size = gd.mv.scene_size;
      if (size.x == 0 || size.y == 0 || size.x > scene_size.x || size.y > scene_size.y)
         return false;

      const bool output_recreated = EnsureSRTextures(native_device, &device_data, size, std::addressof(gd.sr_output_srv), &gd.sr_input);
      if (!device_data.sr_output_color || !gd.sr_output_srv || !gd.sr_input.srv || !gd.sr_input.rtv)
      {
         device_data.sr_suppressed = true;
         return false;
      }
      // The exposure exists from the first upscale that takes it (the bridge restarts its helper on a new input): 1 until the inner clip
      // writes it
      if (UsesSRExposure(device_data.sr_type) && !gd.sr_exposure.texture &&
          EnsureTextureViews(native_device, uint2{1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.sr_exposure))
      {
         constexpr float one[4] = {1.f, 1.f, 1.f, 1.f};
         native_device_context->ClearUnorderedAccessViewFloat(gd.sr_exposure.uav.get(), one);
      }

      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, decode_ps,
         gd.sr_target_srv.get(), gd.sr_input.rtv.get(), size.x, size.y, true);
      bool drawn = false;
      {
         const SRDrawLock sr = LockSRForDraw(device_data);
         if (!sr.implementation)
            return false;
         // XeSS takes its responsive pixel mask from context creation on, so every draw then passes one (last scene's if the fill skipped
         // this one's)
         const bool xess_mask = sr.type == SR::Type::XeSS && MotionVectorGame::ReactiveMaskUsed(device_data) && gd.mv.reactive;
         const SR::SettingsData settings_data = {
            .output_width = size.x,
            .output_height = size.y,
            .render_width = size.x,
            .render_height = size.y,
            // The scene's S decoded to linear (fp16 once upgraded, the values above 1 kept), no exposure or tonemap before this point
            .hdr = true,
            // The motion vectors are UV deltas of the target (see "Luma_REHD_MotionVectorFill.hlsl"), previous minus current
            .mvs_x_scale = float(scene_size.x),
            .mvs_y_scale = float(scene_size.y),
            .auto_exposure = !UsesSRExposure(sr.type),
            .exposure_texture = UsesSRExposure(sr.type),
            .reactive_mask = xess_mask,
            .render_preset = dlss_render_preset,
         };
         sr.implementation->UpdateSettings(sr.instance_data, native_device_context, settings_data);
         // FSR requires a FOV (it errors on 0): a camera without an up axis or a usable projection keeps the last ones. The frame camera
         // is fViewProj, a row vector view projection with a standard depth (near at 0).
         const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(reinterpret_cast<const float*>(gd.mv.camera->data() + MotionVectorPatches::frame_camera.row * 16), /* row_vectors */ true);
         if (camera.vert_fov > 0.0)
         {
            gd.sr_vert_fov = float(camera.vert_fov);
         }
         if (camera.near_plane > 0.0)
         {
            gd.sr_near_plane = float(camera.near_plane);
            gd.sr_far_plane = float(camera.far_plane);
         }
         const SR::SuperResolutionImpl::DrawData draw_data = {
            .reset = device_data.force_reset_sr || output_recreated,
            .output_color = device_data.sr_output_color.get(),
            .source_color = gd.sr_input.texture.get(),
            .motion_vectors = gd.mv.texture.get(),
            .depth_buffer = gd.mv.device_depth.get(),
            .exposure = (UsesSRExposure(sr.type) ? gd.sr_exposure.texture.get() : nullptr),
            .bias_mask = ((reactive_mask || xess_mask) ? gd.mv.reactive.get() : nullptr),
            .transparency_alpha = (reactive_mask ? gd.mv.transparency.get() : nullptr),
            // As applied (pixels, +y down)
            .jitter_x = gd.mv.jitter[0],
            .jitter_y = gd.mv.jitter[1],
            .vert_fov = gd.sr_vert_fov,
            .near_plane = gd.sr_near_plane,
            .far_plane = gd.sr_far_plane,
         };
         drawn = sr.implementation->Draw(sr.instance_data, native_device_context, draw_data);
         // Not while the bridge's helper starts (the color copied as it is): SMAA stays on and the next frame resets
         device_data.has_drawn_sr = drawn && sr.implementation->IsReady(sr.instance_data);
      }
      if (!drawn)
      {
         device_data.sr_suppressed = true;
         return false;
      }
      // Encoded back into the scene. The RGB write mask keeps the scene's alpha (unknown use).
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.rgb_blend_state.get(), nullptr, copy_vs, encode_ps,
         gd.sr_output_srv.get(), gd.sr_target_rtv.get(), size.x, size.y, true);
      return true;
   }

   // Ends the scene at the bright pass, before it draws: last frame's matrix map for the next frame, the fill (the last camera motion,
   // the depth, the reactive masks), then the upscaler into the copy of the scene color the bright pass reads
   static void EndScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.mv.scene_open = false;
      gd.mv.scene_done = true;
      SceneMotionVectors::FlushVertexCopies(&gd.mv, native_device_context);
      // The scene rendered this frame, also when no post pass flags it (Core's SR tick reads it)
      device_data.has_drawn_main_post_processing = true;
      // After every reader of this frame's map (the shadow maps and the scene come before) and before the CPU writes the next one, on
      // the draw thread (dgVoodoo may present from another one)
      if (gd.matrix_map_this_frame)
      {
         D3D11_TEXTURE2D_DESC map_desc;
         gd.matrix_map->GetDesc(&map_desc);
         if (EnsureTextureViews(native_device, {map_desc.Width, map_desc.Height}, map_desc.Format, D3D11_BIND_SHADER_RESOURCE, &gd.previous_matrix_map))
         {
            native_device_context->CopyResource(gd.previous_matrix_map.texture.get(), gd.matrix_map.get());
            gd.previous_matrix_map_frame = cb_luma_global_settings.FrameIndex;
#if DEVELOPMENT
            gd.previous_matrix_map_copies++;
#endif
         }
      }
      // The upscaler draws into the bright pass' t0 in place: the game's copy of the scene color, which the bright pass and the inner clip
      // read (RE1: CopyResource right before it; RE0: a copy of the viewport, then a half resolution layer blended over it by 0xD264713A,
      // live 2026-12-13). Without one at the scene's size the frame would show the jittered scene: the upscaler gives way.
      com_ptr<ID3D11ShaderResourceView> scene_srv;
      native_device_context->PSGetShaderResources(0, 1, &scene_srv);
      com_ptr<ID3D11Resource> scene_color;
      if (scene_srv)
      {
         scene_srv->GetResource(&scene_color);
      }
      if (gd.sr_active && scene_color != gd.sr_target)
      {
         gd.sr_target = scene_color;
         gd.sr_target_rtv.reset();
         gd.sr_target_srv.reset();
         com_ptr<ID3D11Texture2D> texture;
         if (scene_color && SUCCEEDED(scene_color->QueryInterface(&texture)))
         {
            D3D11_TEXTURE2D_DESC desc;
            texture->GetDesc(&desc);
            D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc;
            scene_srv->GetDesc(&srv_desc);
            if (desc.SampleDesc.Count == 1 && uint2{desc.Width, desc.Height} == gd.mv.scene_size && (desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0)
            {
               const CD3D11_RENDER_TARGET_VIEW_DESC rtv_desc(D3D11_RTV_DIMENSION_TEXTURE2D, srv_desc.Format);
               const CD3D11_SHADER_RESOURCE_VIEW_DESC texture_srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, srv_desc.Format, 0, 1);
               if (FAILED(native_device->CreateRenderTargetView(texture.get(), &rtv_desc, &gd.sr_target_rtv)) || FAILED(native_device->CreateShaderResourceView(texture.get(), &texture_srv_desc, &gd.sr_target_srv)))
               {
                  gd.sr_target_rtv.reset();
                  gd.sr_target_srv.reset();
               }
            }
         }
      }
      {
         DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         graphics_state.Cache(native_device_context, device_data.uav_max_count);
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         // The reactive and transparency & composition masks, written by the fill from what the alpha blended draws wrote
         const bool reactive = MotionVectorGame::ReactiveMaskUsed(device_data) && gd.mv.reactive_target_srv;
         const uint2 size = gd.mv.scene_size;
         if (reactive && GetViewTextureSize(gd.mv.reactive_target_srv.get()) == size)
         {
            SceneMotionVectors::EnsureReactiveMasks(&gd.mv, native_device, native_device_context, size, /*previous*/ false);
         }
         const bool write_reactive = reactive && gd.mv.reactive_uav && gd.mv.transparency_uav;
         gd.mv_filled = std::exchange(gd.mv.fill_pending, false) && FillMotionVectors(native_device, native_device_context, device_data, write_reactive, /* last_fill */ true);
         // The upscaler's depth comes from the fill
         if (gd.sr_active && gd.mv_filled && gd.sr_target_rtv)
         {
            [[maybe_unused]] const bool upscaled = DrawUpscaler(native_device, native_device_context, device_data, write_reactive);
#if DEVELOPMENT
            gd.mv.stats.sr_draws += upscaled;
#endif
         }
         else if (gd.sr_active && gd.mv_filled)
         {
            device_data.sr_suppressed = true;
         }
         compute_state.Restore(native_device_context);
         graphics_state.Restore(native_device_context);
      }
   }

   // The scene's draws with motion vectors or jitter, from its open ("OpenScene") to its end ("EndScene"): the background quads
   // jittered; the mesh draws with motion vectors ("DrawWithMotionVectors", the depth prepass' and the color pass' targets), else
   // jittered if they read fViewProj ("DrawWithJitter"). The screen passes in the scene (0x361F841F) read no camera and stay as they
   // are. Then every draw without a patched shader gets the game's own back, if the last patched draw's are still bound. True if the
   // draw was drawn again.
   static bool DrawSceneMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data,
      reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, std::function<void()>* original_draw_dispatch_func)
   {
      auto& gd = GetGameDeviceData(device_data);
      const bool mesh_draw = (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex && original_draw_dispatch_func && *original_draw_dispatch_func;
      if (gd.mv.active && mesh_draw && gd.mv.scene_open)
      {
         const uint32_t vertex_shader_hash = original_shader_hashes.vertex_shaders[0];
         if (original_shader_hashes.Contains(shader_hashes_Background))
         {
            const bool jitter = DrawBackgroundWithJitter(native_device, native_device_context, cmd_list_data, device_data, vertex_shader_hash, *original_draw_dispatch_func);
#if DEVELOPMENT
            Mcp::Annotate(cmd_list_data, jitter ? "jitter" : "unpatched");
#endif
            if (jitter)
               return true;
         }
         else
         {
            // This frame's "tMatrixMap", at the first draw binding one (a float4 texture at VS t0)
            if (!gd.matrix_map_this_frame)
            {
               com_ptr<ID3D11ShaderResourceView> map_srv;
               native_device_context->VSGetShaderResources(0, 1, &map_srv);
               com_ptr<ID3D11Resource> map_resource;
               if (map_srv)
               {
                  map_srv->GetResource(&map_resource);
               }
               com_ptr<ID3D11Texture2D> map;
               D3D11_TEXTURE2D_DESC map_desc = {};
               if (map_resource && SUCCEEDED(map_resource->QueryInterface(&map)))
               {
                  map->GetDesc(&map_desc);
               }
               if (map_desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT && map_desc.SampleDesc.Count == 1 && map_desc.MipLevels == 1 && map_desc.ArraySize == 1)
               {
                  gd.matrix_map = std::move(map);
                  gd.matrix_map_srv = std::move(map_srv);
                  gd.matrix_map_this_frame = true;
               }
            }
            // Run 2 reads t0 at t64 ("layout.previous_resources_slot"): last frame's map, or this frame's without a copy of the last
            // frame (no object motion from it). Unbound after the draw (set directly, the game's next draws never bind past t15).
            const bool previous_map_valid = g_mv_previous_matrix_map && gd.previous_matrix_map.srv && cb_luma_global_settings.FrameIndex - gd.previous_matrix_map_frame <= 1;
            ID3D11ShaderResourceView* const previous_map = (previous_map_valid ? gd.previous_matrix_map.srv.get() : gd.matrix_map_srv.get());
            const auto draw_with_previous_map = [&]()
            {
               native_device_context->VSSetShaderResources(MotionVectorPatches::layout.previous_resources_slot, 1, &previous_map);
               (*original_draw_dispatch_func)();
               ID3D11ShaderResourceView* const null_srv = nullptr;
               native_device_context->VSSetShaderResources(MotionVectorPatches::layout.previous_resources_slot, 1, &null_srv);
            };
            // Without a query on most draws; a copy, which a refused draw unbinds the motion vector target from
            const PatchedDraws::TargetViews& bound_targets = SceneMotionVectors::BoundTargets(&gd.mv, native_device_context, cmd_list_data);
            ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            std::copy_n(bound_targets.rtvs, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs);
            ID3D11DepthStencilView* const dsv = bound_targets.dsv;
            const bool motion_vectors = SceneMotionVectors::DrawWithMotionVectors<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, draw_with_previous_map, rtvs, dsv);
            if (!motion_vectors)
            {
               SceneMotionVectors::UnbindBlendedTarget(&gd.mv, native_device_context, rtvs, dsv);
            }
            const bool jitter = !motion_vectors &&
                                SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash).camera_offset != 0 &&
                                SceneMotionVectors::DrawWithJitter<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv);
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
      gd.mv.bound_states.RestoreGameShader(native_device_context, &gd.mv.bound_vertex_shader, cmd_list_data.native_state_changes);
      gd.mv.bound_states.RestoreGameShader(native_device_context, &gd.mv.bound_pixel_shader, cmd_list_data.native_state_changes);
      return false;
   }

public:
   // The inner frame's depth clear starts the scene: rooms modelled in 3D have no pre-rendered background pass to open it (live
   // 2026-12-12, a corridor: the clear, then the opaque materials straight away)
   static bool OnClearDepthStencilView(reshade::api::command_list* cmd_list, reshade::api::resource_view dsv, const float* depth, const uint8_t* stencil, uint32_t rect_count, const reshade::api::rect* rects)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (!depth || rect_count != 0 || !device_data || !device_data->game)
         return false;
      com_ptr<ID3D11Resource> cleared;
      reinterpret_cast<ID3D11DepthStencilView*>(dsv.handle)->GetResource(&cleared);
      com_ptr<ID3D11Texture2D> cleared_texture;
      if (FAILED(cleared->QueryInterface(&cleared_texture)))
         return false;
      D3D11_TEXTURE2D_DESC desc;
      cleared_texture->GetDesc(&desc);
      if (desc.Format == DXGI_FORMAT_R24G8_TYPELESS && desc.Width == InternalResolution::scene_target_width && desc.Height == InternalResolution::scene_target_height)
      {
         GetGameDeviceData(*device_data).scene_depth_cleared = cleared;
      }
      return false;
   }

   // Core's motion vector events (the motion vector target in every blend state, the tracked bindings and the vc4 copies) and the scene's
   // depth clear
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

   explicit ResidentEvilHDRemastersGame(bool is_re0) : is_re0(is_re0)
   {
   }

   // After the addon registration: ReShade's log caches this module's handle on its first call, so a log line before it fails the registration
   void OnLoad(std::filesystem::path& file_path, bool failed) override
   {
      if (!failed)
      {
         InternalResolution::Raise(is_re0);
      }
   }

   void OnInit(bool async) override
   {
      // The canvas stays gamma encoded (1 = paper white) from the outer clips' display map to the swapchain; the GUI blends onto it as
      // vanilla, pre-scaled for its own paper white
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1'); // Gamma 2.2 in and out, as the other D3D9 games under the same wrapper
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // The manual paper white slider, as the other dgVoodoo mods
      use_os_reference_white_level = false;

      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.Dithering = 1.f;
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.ColorGradingIntensity = 1.f;
      default_luma_global_game_settings.FilmGrainIntensity = 1.f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // SMAA: Core registers its 6 passes ("Luma_SMAA_impl.hlsl"); the predication mask from the scene depth
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD Depth Edges CS"), ShaderDefinition("Luma_REHD_DepthEdges", reshade::api::pipeline_subobject_type::compute_shader));
      // SMAA T2x's own passes ("SMAA_T2X" in "Luma_SMAA_impl.hlsl"). The edge detection and the vertex shaders are 1x's.
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD SMAA T2x Blending Weight Calculation PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD SMAA T2x Neighborhood Blending PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD SMAA T2x Resolve PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      // The motion vectors' fill: the upscalers' depth and the camera motion from the scene depth
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD Motion Vector Fill CS"), ShaderDefinition{.file_name = "Luma_REHD_MotionVectorFill", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // The upscalers' input decoded to linear, their output encoded back into the scene
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD SR Decode PS"),
         ShaderDefinition{.file_name = "Luma_REHD_SRGamma", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "decode_ps"});
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD SR Encode PS"),
         ShaderDefinition{.file_name = "Luma_REHD_SRGamma", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "encode_ps"});
      native_shaders_definitions.emplace(CompileTimeStringHash("REHD SR Exposure CS"), ShaderDefinition{.file_name = "Luma_REHD_SRExposure", .type = reshade::api::pipeline_subobject_type::compute_shader});

      sr_game_tooltip = "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n";

#if DEVELOPMENT
      Mcp::RegisterCounters({{"internal_resolution.width", &InternalResolution::scene_width}, {"internal_resolution.height", &InternalResolution::scene_height},
         { "internal_resolution.patched_sites",
            &InternalResolution::patched_sites }});
      Mcp::RegisterToggles({{"hide_ui", &g_hide_ui}, {"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"smaa_predication", &g_smaa_predication}, {"mv_enable", &g_mv_enable},
         {"mv_previous_matrix_map", &g_mv_previous_matrix_map}, { "sr_reactive_enable",
            &g_sr_reactive_enable }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}});
      Mcp::RegisterInts({{"mv_debug_view", &g_mv_debug_view, MV_DEBUG_VIEW_OFF, MV_DEBUG_VIEW_FIRST_MASK + 1}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("scene.snapshot", scene_srv), MCP_GAME_TEXTURE("smaa.depth", scene_depth_srv), MCP_GAME_TEXTURE("smaa.pred_mask", smaa_predication.srv),
         MCP_GAME_TEXTURE("mv.velocity", mv.texture), MCP_GAME_TEXTURE("mv.depth", mv.device_depth), MCP_GAME_TEXTURE("mv.previous_matrix_map", previous_matrix_map.texture),
         MCP_GAME_TEXTURE("sr.reactive", mv.reactive), MCP_GAME_TEXTURE("sr.transparency", mv.transparency), MCP_GAME_TEXTURE("sr.draws_mask", mv.reactive_target),
         MCP_GAME_TEXTURE("sr.input", sr_input.srv), MCP_GAME_TEXTURE("sr.output", sr_output_srv), MCP_GAME_TEXTURE("sr.exposure", sr_exposure.srv)});
#endif
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new ResidentEvilHDRemastersGameDeviceData;
      auto& gd = GetGameDeviceData(device_data);
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
      native_device->CreateBlendState(&blend_desc, &gd.rgb_blend_state);
#if DEVELOPMENT
      Mcp::RegisterCounters({{"smaa.runs_total", &gd.smaa_runs}, {"smaa.predicated_runs_total", &gd.smaa_predicated_runs}, {"smaa.fxaa_copies_total", &gd.fxaa_copies},
                               {"smaa.fxaa_copy_mismatches_total", &gd.fxaa_copy_mismatches}, {"smaa.t2x_resolves_total", &gd.t2x_resolves},
                               { "mv.previous_matrix_map_copies_total",
                                  &gd.previous_matrix_map_copies }},
         &device_data);
      // The last complete frame's counts ("mv.*"), the patched shader caches ("luma_mv_patches")
      SceneMotionVectors::RegisterDevValues(gd.mv, &device_data);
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
      if (!cmd_list_data.is_primary)
         return DrawOrDispatchOverrideType::None;
      auto& gd = GetGameDeviceData(device_data);

      // The scene's start: the scene depth (SMAA's predication, the fill) and the scene's open. The background's depth pass, else the
      // first draw into the inner frame's depth after its clear (rooms without a pre-rendered background)
      bool scene_start = original_shader_hashes.Contains(shader_hashes_SceneStart);
      if (!scene_start && gd.scene_depth_cleared && !gd.scene_depth_this_frame)
      {
         com_ptr<ID3D11DepthStencilView> bound_dsv;
         native_device_context->OMGetRenderTargets(0, nullptr, &bound_dsv);
         if (bound_dsv)
         {
            com_ptr<ID3D11Resource> bound_depth;
            bound_dsv->GetResource(&bound_depth);
            scene_start = bound_depth.get() == gd.scene_depth_cleared.get();
         }
      }
      if (scene_start)
      {
         gd.scene_depth_cleared.reset();
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(0, nullptr, &dsv);
         com_ptr<ID3D11Texture2D> depth;
         if (dsv)
         {
            com_ptr<ID3D11Resource> resource;
            dsv->GetResource(&resource);
            resource->QueryInterface(&depth);
         }
         if (depth != gd.scene_depth)
         {
            gd.scene_depth_srv.reset();
            gd.scene_depth = std::move(depth);
            D3D11_TEXTURE2D_DESC depth_desc = {};
            if (gd.scene_depth)
            {
               gd.scene_depth->GetDesc(&depth_desc);
            }
            if (depth_desc.Format == DXGI_FORMAT_R24G8_TYPELESS && depth_desc.SampleDesc.Count == 1 && (depth_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0)
            {
               const CD3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
               native_device->CreateShaderResourceView(gd.scene_depth.get(), &depth_srv_desc, &gd.scene_depth_srv);
            }
         }
         gd.scene_depth_this_frame = gd.scene_depth_srv != nullptr;
         if (gd.mv.active && !gd.mv.scene_open && !gd.mv.scene_done && gd.scene_depth_this_frame)
         {
            OpenScene(native_device, native_device_context, device_data);
         }
      }
      // The bright pass ends the scene (the last pass into the scene color is before it)
      else if (original_shader_hashes.Contains(shader_hashes_BrightPass) && gd.mv.scene_open)
      {
#if DEVELOPMENT
         gd.mv.stats.ended_by = original_shader_hashes.pixel_shaders[0];
#endif
         EndScene(native_device, native_device_context, device_data);
      }
      if (DrawSceneMotionVectors(native_device, native_device_context, cmd_list_data, device_data, stages, original_shader_hashes, original_draw_dispatch_func))
         return DrawOrDispatchOverrideType::Replaced;

      const auto draws_into_output = [&]()
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         const uint2 target_size = GetViewTextureSize(rtv.get());
         return float(target_size.x) == device_data.output_resolution.x && float(target_size.y) == device_data.output_resolution.y;
      };
      // Hide UI: only into a target of the output's size, one drawn into an offscreen target may be cached by the game
      if (g_hide_ui && original_shader_hashes.Contains(shader_hashes_GUI))
         return (draws_into_output() ? DrawOrDispatchOverrideType::Replaced : DrawOrDispatchOverrideType::None);
      // RE0's outer chain draws 0x895EBA03 too, twice, into the output sized canvas (live 2026-12-13, trace "re0_first_census"): only its
      // inner frame (the 25:16 2400x1536 target, scaled) takes the exposure, SMAA and RCAS
      const auto re0_outer_clip = [&]()
      { return is_re0 && draws_into_output(); };
      if (gd.sr_active && UsesSRExposure(device_data.sr_type) && original_shader_hashes.Contains(shader_hashes_InnerClip) && !re0_outer_clip())
      {
         WriteSRExposure(native_device_context, cmd_list_data, device_data);
      }
      // RE0 has no outer clip: its inner frame's color correct is the last pass with the scene alone ("0xD0651692" then composites it
      // onto the output canvas), and the output sized inner clip draws the outer canvas under it. Both take the display map
      // ("LumaData.CustomData1" 1, "ColorCorrect_*", "InnerClip_*").
      if (is_re0 && (original_shader_hashes.Contains(shader_hashes_ColorCorrect) || (original_shader_hashes.Contains(shader_hashes_InnerClip) && re0_outer_clip())))
      {
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, 1);
         updated_cbuffers = true;
         return DrawOrDispatchOverrideType::None;
      }
      // The game's FXAA goes with SMAA, and once the upscaler antialiased the frame (while the bridge's helper starts it stays). SMAA's
      // shaders are looked up only at the two passes that need them.
      const bool smaa_enabled = g_smaa_enable && !device_data.has_drawn_sr;
      const bool rcas = g_rcas_sharpness > 0.f;
      if (!smaa_enabled && !device_data.has_drawn_sr && !rcas)
         return DrawOrDispatchOverrideType::None;

      if (original_shader_hashes.Contains(shader_hashes_FXAA))
      {
         if (!(smaa_enabled && HasSMAAShaders(device_data)) && !device_data.has_drawn_sr)
            return DrawOrDispatchOverrideType::None;
         const bool copied = CopyInsteadOfFXAA(native_device_context);
#if DEVELOPMENT
         if (copied)
         {
            gd.fxaa_copies++;
         }
         else
         {
            gd.fxaa_copy_mismatches++;
         }
#endif
         return (copied ? DrawOrDispatchOverrideType::Replaced : DrawOrDispatchOverrideType::None);
      }

      if (!original_shader_hashes.Contains(shader_hashes_InnerClip) || !original_draw_dispatch_func || !*original_draw_dispatch_func)
         return DrawOrDispatchOverrideType::None;
      const bool smaa = smaa_enabled && HasSMAAShaders(device_data);
      if (!smaa && !rcas)
         return DrawOrDispatchOverrideType::None;
      ComPtr<ID3D11RenderTargetView> target_rtv;
      native_device_context->OMGetRenderTargets(1, target_rtv.put(), nullptr);
      if (!target_rtv)
         return DrawOrDispatchOverrideType::None;
      // Core binds these for a replaced shader only after this returns
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData);
      updated_cbuffers = true;
      (*original_draw_dispatch_func)();
      if (smaa && SnapshotScene(native_device, native_device_context, &gd, target_rtv.get()))
      {
         DrawSMAAOnScene(native_device, native_device_context, device_data, target_rtv.get());
      }
      // RCAS after SMAA or the upscaler, on a snapshot of the antialiased frame (RE4 2005's). With neither, it sharpens before the game's
      // FXAA, which still reads the clip's edge metric from the alpha RCAS keeps.
      if (rcas)
      {
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (PrepareRCAS(native_device, device_data) && SnapshotScene(native_device, native_device_context, &gd, target_rtv.get()))
         {
            DrawRCAS(native_device_context, device_data, gd.scene_srv.get(), target_rtv.get(), g_rcas_sharpness);
         }
      }
      return DrawOrDispatchOverrideType::Replaced;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.scene_depth_this_frame = false;

      // DLAA/FSR/XeSS/Luma TAA: the history restarts after any frame it didn't draw (menus, loading, just picked); the selection, SMAA
      // T2x and the motion vector state are fixed here for the next frame.
      gd.mv_jitter_allowed = device_data.has_drawn_sr;
      gd.sr_active = LatchSRFrame(device_data);
      gd.t2x_phase = -1;
      gd.mv_filled = false;
      // The upscaler wins over T2x; its history goes once it's off
      const bool t2x_active = g_smaa_enable && g_smaa_t2x && !gd.sr_active;
      if (gd.t2x_active && !t2x_active)
      {
         gd.t2x_frames.Release();
      }
      gd.t2x_active = t2x_active;
      const bool mv_active = gd.sr_active || g_mv_enable || gd.t2x_active;
      // The uploads the buffer hooks missed while motion vectors were off make every earlier copy stale
      if (!gd.mv.active.exchange(mv_active) && mv_active)
      {
         gd.mv.constants.Restart();
      }
      // None picked: Core stopped the SR bridge's helper ("ReleaseResources"), our upscaler inputs and output go too, and with the motion
      // vectors off their resources (taken again at the next scene, so a resize doesn't keep them alive)
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false))
      {
         // Our view of Core's output ("sr_output_color") and the upscaler's inputs, recreated at the next upscale
         gd.sr_output_srv.reset();
         gd.sr_input = {};
         gd.sr_exposure = {};
         gd.sr_target.reset();
         gd.sr_target_rtv.reset();
         gd.sr_target_srv.reset();
         if (!mv_active)
         {
            const std::unique_lock lock(gd.mv.mutex);
            gd.mv.ReleaseSceneResources();
         }
      }
      if (!mv_active)
      {
         gd.matrix_map.reset();
         gd.matrix_map_srv.reset();
         gd.previous_matrix_map = {};
      }
      gd.mv.constants.TrimPool(gd.mv.active);
      // SMAA's resources go once it stopped running (MEM-11)
      if (gd.smaa_metrics_buffer && cb_luma_global_settings.FrameIndex - gd.smaa_frame > IDLE_RELEASE_FRAMES)
      {
         ReleaseSMAAIntermediates(device_data);
         gd.scene_srv.reset();
         gd.scene_texture.reset();
         gd.scene_depth_srv.reset();
         gd.scene_depth.reset();
         gd.smaa_predication = {};
         gd.smaa_metrics_buffer.reset();
      }
      gd.t2x_frames.ReleaseIfIdle(cb_luma_global_settings.FrameIndex, IDLE_RELEASE_FRAMES);
      // The reactive masks go once the fill stopped writing them (DLSS, the masks off)
      if (gd.mv.reactive_target && cb_luma_global_settings.FrameIndex - gd.mv.sr_reactive_frame > IDLE_RELEASE_FRAMES)
      {
         const std::unique_lock lock(gd.mv.mutex);
         gd.mv.ReleaseReactiveMasks();
      }
      // A scene nothing ended (no bright pass: menus, inventory, map) ends here: its state (and its jitter) must not reach the next
      // frame's draws
      gd.mv.scene_open = false;
      gd.mv.scene_done = false;
      gd.mv.frame_ended = true;
      gd.mv.fill_pending = false;
      gd.matrix_map_this_frame = false;
      // The upscalers' mip bias, once the upscaler draws (Core biases the upgraded samplers)
      SetTextureMipLodBias(nullptr, device_data,
         ((gd.sr_active && gd.mv_jitter_allowed) ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
#if DEVELOPMENT
      gd.mv.stats.constants_pool = uint32_t(gd.mv.constants.pool.size());
      gd.mv.last_stats = std::exchange(gd.mv.stats, {});
      {
         const std::shared_lock lock(gd.mv.mutex);
         UpdateMVDebugView(device_data, g_mv_debug_view, gd.mv.texture.get(), true, {gd.mv.reactive.get(), gd.mv.transparency.get()});
      }
#endif
   }

   void LoadConfigs() override
   {
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", gs.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "FilmGrainIntensity", gs.FilmGrainIntensity);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", gs.BloomIntensity);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;

      auto& gd = GetGameDeviceData(device_data);

      ImGui::SeparatorText("Anti-Aliasing");
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: "forced" off, its value kept
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true,
         "Replaces the game's FXAA with SMAA (works with the game's Anti-Aliasing setting on or off; not used with DLSS/FSR/XeSS or Luma TAA).", gd.sr_active);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false,
         "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS or Luma TAA.",
         gd.sr_active || !g_smaa_enable);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");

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

      ImGui::SeparatorText("Effects");
      DrawSettingSlider("Film Grain Intensity", "FilmGrainIntensity", &gs.FilmGrainIntensity, gs_def.FilmGrainIntensity, 0.f, 1.f, "Scales the game's film grain (1 = vanilla, 0 = off).");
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
         ImGui::SetTooltip("Draws the scene with the motion vector shaders without an upscaler. The image must not change; the debug view is\nblack with a static camera and lights up only what moves. Not saved.");
      }
      DrawMVDebugViewCombo(&g_mv_debug_view, {"Reactive Mask", "T&C Mask"});
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      ImGui::Checkbox("Previous Matrix Map", &g_mv_previous_matrix_map);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("The skinned and animated meshes' previous positions from last frame's tMatrixMap (off: this frame's, camera motion only).");
      }
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"%s\" is developed by DristoforColumb and is open source and free.\n"
         "%s\n"
         "It runs through dgVoodoo2 (DirectX 9 -> 11).\n"
         "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
         "Thanks to the Luma team and contributors.\n"
         "If you enjoy it, consider donating.",
         (is_re0 ? "Resident Evil 0" : "Resident Evil HD Remaster"),
         "It adds HDR, DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA, and replaces the game's FXAA with SMAA (with T2x), plus a higher internal resolution.");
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
                  "\nAMD FidelityFX (FSR)"
                  "\nNVIDIA NGX (DLSS)"
                  "\nIntel XeSS"
                  "\ndgVoodoo2 by Dege (DirectX 9 -> 11 wrapper, required)");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   // Core's motion vector events (with a known exe), registered after "CoreMain" and unregistered before it, as in RE4 2005
   static bool motion_vector_events = false;
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      const char* project_name = PROJECT_NAME;
      const char* cleared_project_name = ((project_name[0] == '_') ? (project_name + 1) : project_name);

      uint32_t mod_version = 1;
      // For both exes: the game name also names the shader folder ("Resident Evil HD Remasters")
      Globals::SetGlobals(cleared_project_name, "Resident Evil HD Remasters Luma mod", "", mod_version);

      std::string executable_name = System::GetProcessExecutableName();
      std::transform(executable_name.begin(), executable_name.end(), executable_name.begin(), [](unsigned char c)
         { return char(std::tolower(c)); });
      if (executable_name == "re0hd.exe" || executable_name == "bhd.exe")
      {
         game = new ResidentEvilHDRemastersGame(executable_name == "re0hd.exe");

         // The game asks for exclusive fullscreen, which the scRGB swapchain can't take. As in the other dgVoodoo mods, "force_borderless"
         // also covers leaving fullscreen, so the window can't come back with a title bar.
         prevent_fullscreen_state = true;
         force_borderless = true;

         swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
         swapchain_upgrade_type = SwapchainUpgradeType::scRGB;

         // Two RGBA8 bounds: the inner frame ("InternalResolution": RE1 4:3, RE0 the 25:16 2400x1536 target) and its post chain, upgraded at
         // creation by size; and the output sized canvas the outer clips write, upgraded by writer (indirect, so dgVoodoo's own creation
         // formats stay), with the FXAA and copy targets after it through the chain.
         // Not "SwapchainAspectRatio": the 1920x1080 depth pack target (0x516005CE) and the outer chain's RGBM-like downsamples must stay RGBA8.
         // "No1Px": dgVoodoo fills unused SRV slots with 1x1 placeholders, which pass the aspect filter.
         texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
         enable_indirect_texture_format_upgrades = true;
         texture_format_upgrades_on_creation = true;
         enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectAndIndirectDependencies;
         texture_upgrade_formats = {
            reshade::api::format::r8g8b8a8_typeless, // dgVoodoo's D3D9 A8R8G8B8 surfaces
         };
         texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::CustomAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;
         texture_format_upgrades_2d_custom_aspect_ratios = {4.f / 3.f, 2400.f / 1536.f};
         // The outer clips ("OuterClip_*.ps_5_0.hlsl"), one per AA option
         for (const uint32_t hash : {0xA80B1DD8u, 0xE300448Du, 0xA6203791u, 0x0D0C90FAu, 0x95EBDF34u, 0x8C64DD78u, 0xA966CB54u, 0xD78EF51Du})
         {
            auto_texture_format_upgrade_shader_hashes[hash] = {.rtv_slots = {0}};
         }
         // The movies' Y'CbCr decode into the movie texture ("Video_0xE223E666_0x2AAF728C.ps_5_0.hlsl"), so Video AutoHDR can go above 1.
         // The texture has the movie's size (1920x1080), which the size filters above reject.
         for (const uint32_t hash : {0xE223E666u, 0x2AAF728Cu})
         {
            auto_texture_format_upgrade_shader_hashes[hash] = {.rtv_slots = {0}, .any_size = true};
         }

         shader_defines_data.append_range(std::vector<ShaderDefineData>{
            {"TONEMAP_TYPE", '1', true, false, "0 - SDR: Vanilla (clipped reference)\n1 - HDR: C-infinity display map + MacLeod-Boynton hue emulation; SDR: rolloff to white from 0.8", 1},
         });
         assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

         // The upscalers' mip bias reaches only upgraded samplers, as in the other dgVoodoo mods. The scene's materials sample anisotropic
         // already: no "force_upgrade_linear_samplers".
         motion_vector_events = true;
         enable_samplers_upgrade = true; // Read at boot only: it can't change after device creation
         samplers_upgrade_mode = 4;
      }
      else
      {
         reshade::log::message(reshade::log::level::warning, "[Resident Evil HD Remasters] Unknown exe (not re0hd.exe or bhd.exe): the mod stays inactive");
      }
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH && motion_vector_events)
   {
      ResidentEvilHDRemastersGame::SetEvents(false);
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   if (ul_reason_for_call == DLL_PROCESS_ATTACH && motion_vector_events)
   {
      ResidentEvilHDRemastersGame::SetEvents(true);
   }

   return TRUE;
}
