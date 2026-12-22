// The Witcher Enhanced Edition Luma mod (Aurora engine, 32-bit, DX9 -> D3D11 through dgVoodoo2).
//
// Hashes are of dgVoodoo's translations (2.87.3), precomputed offline for every .bfx blob. The game has no motion vectors or jitter
// of its own: the upscalers' are built by patched shaders (see "MotionVectorPatches.h"), as in Mass Effect 2007 under the same wrapper.

// The MessageBox is invisible under a borderless/fullscreen game and blocks the loader -> ReShade error 1114.
#define DISABLE_AUTO_DEBUGGER 1

#define GAME_THE_WITCHER 1

#define ENABLE_NGX 0 // NGX is x64-only and the game is 32-bit: DLSS and FSR run in the SR bridge's x64 helper
#define ENABLE_FIDELITY_SK 0
// A "Super Resolution" choice next to the SR bridge's DLSS, FSR and XeSS, drawn in process on any GPU
#define ENABLE_LUMA_TAA 1
#define GEOMETRY_SHADER_SUPPORT 0
// Outside DEVELOPMENT only this define makes original_draw_dispatch_func non-null (the motion vector draws redo the game's)
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// The game ships no shader AA (MSAA only), so SMAA adds rather than replaces
#define ENABLE_SMAA 1
#define ENABLE_RCAS 1
// Core's bloom pyramid in place of the ColorGlow chain's blur (see "kGlowBrightpassHashes")
#define ENABLE_BLOOM 1
// SMAA's area texture without the U-shape smoothing (see "Luma_SMAA_impl.hlsl")
#define SMAA_SMOOTH_U_SHAPES 0
// Every game pixel shader gets the output clamp of its vanilla UNORM targets (see "OutputClamp.h")
#define LUMA_PATCH_BYTECODE_SYNC 1

#include "..\..\Core\core.hpp"
#include "..\..\External\WDK\includes\d3d11TokenizedProgramFormat.hpp"
#include "MotionVectorPatches.h"
#include "OutputClamp.h"
#include "VertexShaderRegisters.h"
#include "D3D9StateFilter.h"
#include "..\..\Core\includes\patched_draws.h"
#include "..\..\Core\includes\coverage_patch.h"

// dgVoodoo's present blit (one hash on both builds)
static constexpr uint32_t kPresentBlitHash = 0x880A17D3;

// The scene's first full screen post passes (Lua "fullscreenfx.luc" effects; no material draws with them): the upscaler runs right
// before the first one. Hashes shared with materials (pass_fx 0x0BCB25C1, colorfill/zdepth 0xA1D2337D) and the mid-scene ones
// (shadow_blur_fx, shadows_fx) aren't here. A frame without post passes ends at the scene depth's clear before the UI (see
// "OnClearDepthStencilView"), else at dgVoodoo's present blit (the UI is then in the scene).
// Each pass's 2.87.x hash, then its dgVoodoo 2.81.3 twin (the Linux package's build, mapped offline by hashing the same blob's
// translation). The present blit has one hash on both.
static const ShaderHashesList kScenePostHashes = {
   .pixel_shaders = {
      0x61CDDC46,
      0xE8A076ED, // brightpass_fx (ColorGlow)
      0x54F4B86D,
      0xCFC5BB0A, // glow_fx
      0xD1FDE9E9,
      0x6974CDB7, // whitebalance_fx
      0xCA9E344E,
      0x0A85AF36, // depthoffield_fx
      0x4849C51A,
      0xA5AEBDA4, // gauss_blur_fx: the depth of field blurs read the scene before depthoffield_fx (ColorGlow runs it after brightpass)
      0x50FD3FE1,
      0x8410A6B3, // critical_fx
      0x6E9147B5,
      0xC68DE01D, // critwounds_fx
      0xC01126F7,
      0xB4FD4526, // combine_fx
      0x5FF3FE91,
      0xDF1905DE, // colorsat_fx
      0x5F248BF2,
      0x4C66CBA7, // sharpen_fx
      0xFD2B943E,
      0x9ECB68B8, // desaturate_fx
      0x91918250,
      0x5CA8D71D, // bright_comb_fx
      0x6A9F9020,
      0xA35EF554, // brigness_comb_fx
      0xE1CDC3DD,
      0x1C60B29F, // brightness_fx
      0x631B0782,
      0x3D468B17, // contrast_fx
      0x1A254A59,
      0x4FFE63B7, // darkvisionpt_fx
      0x3FC6FC68,
      0xF5DDCB54, // drunk_fx
      0x4A7EB438,
      0xA76743CB, // nightvision_fx
      0xAC41E55F,
      0x799E380A, // nvisionsimp_fx
      0x98CC7D53,
      0xE2B07905, // radial_blur_fx
      0xE9F54A6E,
      0x70C03501, // toxic_fx
      0x06D874F0,
      0xD7BFB176, // underwater_fx
      0xD0F29A4D,
      0xC3E9671F, // grayscale_fx
      0x6053C355,
      0x64BFD62F, // inverse_fx
      0x8E401E4C,
      0x9F2D45E6, // blind_fx
      0x8B80BE48,
      0x0D816226, // glowclrfiltr_fx
      0x43CE8048,
      0x9EFFE20C, // wobble_fx
      kPresentBlitHash,
   }};

// ColorGlow, the game's bloom chain, 2.87.x then 2.81.3. The brightpass reads the fp16 scene copy "full" at t0 and its cb4 c2.w is
// the area's threshold, which "Luma_Bloom_impl.hlsl" reads while the pyramid is drawn there; the glow composite adds it.
static constexpr uint32_t kGlowBrightpassHashes[] = {0x61CDDC46, 0xE8A076ED};
static constexpr uint32_t kGlowCompositeHashes[] = {0x54F4B86D, 0xCFC5BB0A};
// Luma bloom output for the glow composite replacement, clear of its t0/t1
static constexpr uint32_t kLumaBloomSlot = 6;
// Fitted offline to the vanilla blur's impulse response: output mip 2 alone, an anti-aliased downsample to 1/8 res
// and a Gaussian there (sigma ~14.5 px vs vanilla's ~13.9). The game's blur offsets are 4 / screen res, a fixed radius in pixels at
// any resolution, so the pyramid follows the scene size (no "reference_height") to keep it.
static constexpr float g_bloom_sigmas[] = {1.5f, 1.f, 3.5f};
static constexpr int kBloomOutputMip = 2;
// Mirrored into GameSettings.LumaBloomEnable for the glow composite
static bool g_luma_bloom_enable = true;

// The Bink pass (2.87.x, 2.81.3): not GUI
const ShaderHashesList shader_hashes_Video = {.pixel_shaders = {0x72C37F0F, 0x6955CA90}};

// Motion vectors for the upscaler: the scene's draws into the fp16 scene draw with patched shaders (Core's "SceneMotionVectors") that
// also write an extra target, the vertex shader's second run reading the draw's previous frame vc4
using SceneMotionVectors::PixelShaderPatch;
#if DEVELOPMENT
static bool g_mv_enable = false; // Motion vectors without an upscaler
static int g_mv_debug_view = MV_DEBUG_VIEW_OFF;
static bool g_mv_force_jitter = false;       // The projection jitter without an upscaler
static bool g_sr_reactive_enable = true;     // FSR's and Luma TAA's reactive and transparency & composition masks
static float g_sr_reactive_scale = 1.f;      // The additive draws' reactivity, scaled (AMD's default 1)
static float g_sr_reactive_threshold = 0.5f; // The alpha blended draws': under it 0, over it 0.9 (AMD's 0.2)
#else
static constexpr bool g_mv_enable = false;
static constexpr bool g_mv_force_jitter = false;
static constexpr bool g_sr_reactive_enable = true;
static constexpr float g_sr_reactive_scale = 1.f;
static constexpr float g_sr_reactive_threshold = 0.5f;
#endif
static bool g_smaa_enable = true;
static bool g_smaa_t2x = false;      // SMAA T2x: a two phase jitter and the previous frame, through the upscalers' motion vectors
static float g_rcas_sharpness = 0.f; // RCAS after the upscaler or SMAA (0 = off)
#if DEVELOPMENT
static bool g_smaa_predication = true;      // On geometry, from the scene depth's edges
static float g_smaa_pred_tolerance = 0.02f; // A fraction of view depth (ME1's)
static bool g_smaa_pred_debug = false;      // The predication mask instead of the antialiased scene
#else
static constexpr bool g_smaa_predication = true;
static constexpr float g_smaa_pred_tolerance = 0.02f;
#endif
// "Luma MSAA Enable", with the game's MSAA on: Core's HDR-weighted resolve ("DrawMSAAResolve()") of the fp16 canvas in place of the
// hardware one, and alpha to coverage on the alpha tested materials (Kung Fu Panda's)
static bool g_msaa_resolve_enable = true;
#if DEVELOPMENT
static bool g_msaa_coverage_enable = true; // The alpha to coverage half, for A/B
#else
static constexpr bool g_msaa_coverage_enable = true;
#endif
// dgVoodoo's fixed function alpha test (Aurora's alpha tested materials, ALPHATESTENABLE) with alpha to coverage ("CoveragePatch")
constexpr PixelShaderPatch COVERAGE_PATCH = PixelShaderPatch::GAME_1;
// SMAA's resources go after this many presents without it (the upscaler antialiasing, SMAA off): ~5 s, so menus and loading
// screens between scenes don't recreate them each time
static constexpr uint32_t smaa_idle_release_frames = 300;

// The game's gamma slider is a GDI SetDeviceGammaRamp on the desktop DC (djinni 0x9CA400), not D3D9's, so dgVoodoo
// never sees it, and the OS ramp distorts HDR output. The hook swallows the game's ramps and hands their exponent to the display map
// ("GammaRampExponent"). Calls from this addon (Core's "Reset Gamma Ramp") and ramps of another form pass through.
namespace GammaRamp
{
   static MinHook::HookedFunction<decltype(&SetDeviceGammaRamp)> hooked;
   static HMODULE addon_module = nullptr;
   static std::atomic<float> exponent = 1.f;
#if DEVELOPMENT
   static uint32_t swallowed = 0;
#endif

   // The game's ramp is R = G = B, ramp[i] = trunc(255 * (i / 255)^g) << 8: its g by least squares of log(ramp) over log(i / 255),
   // through the origin, over [16, 240] where the truncation is small, with the half step it drops added back (g within 0.001 over the
   // slider's range). g = 1 has no truncation. 0 for any other ramp.
   static float ExponentOf(const WORD (&ramp)[3][256])
   {
      bool identity = true;
      for (int i = 0; i < 256; i++)
      {
         if (ramp[1][i] != ramp[0][i] || ramp[2][i] != ramp[0][i] || (ramp[0][i] & 0xFF) != 0)
            return 0.f;
         identity &= ramp[0][i] == i << 8;
      }
      if (identity)
         return 1.f;
      double xy = 0.0;
      double xx = 0.0;
      for (int i = 16; i <= 240; i++)
      {
         const double x = std::log(i / 255.0);
         xy += x * std::log(((ramp[0][i] >> 8) + 0.5) / 255.0);
         xx += x * x;
      }
      return std::clamp(float(xy / xx), 0.25f, 4.f);
   }

   static BOOL WINAPI Detour(HDC dc, LPVOID ramp)
   {
      HMODULE caller = nullptr;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(_ReturnAddress()), &caller);
      if (ramp && caller != addon_module)
      {
         if (const float ramp_exponent = ExponentOf(*static_cast<const WORD(*)[3][256]>(ramp)); ramp_exponent > 0.f)
         {
            exponent = ramp_exponent;
#if DEVELOPMENT
            swallowed++;
#endif
            return TRUE;
         }
      }
      return hooked.original(dc, ramp);
   }

   // Once per dll load ("OnInit" can run twice). The desktop ramp goes back to identity: one already there (left by a crash) isn't the
   // game's, which sets its own after the hook.
   static void Install()
   {
      if (hooked.target)
         return;
      GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Detour), &addon_module);
      if (!MinHook::Attach(&hooked, reinterpret_cast<void*>(&SetDeviceGammaRamp), &Detour))
      {
         reshade::log::message(reshade::log::level::error, "[Witcher] SetDeviceGammaRamp hook failed: the game's gamma slider reaches the OS ramp");
         return;
      }
      const HDC dc = GetDC(nullptr);
      WORD ramp[3][256];
      for (int i = 0; i < 256; i++)
      {
         ramp[0][i] = ramp[1][i] = ramp[2][i] = WORD(i * 257);
      }
      hooked.original(dc, ramp);
      ReleaseDC(nullptr, dc);
   }
} // namespace GammaRamp

// The game's IDirect3DDevice9 (witcher.exe 1.5 EE's global at 0xC587BC), for "D3D9StateFilter". Null unless it holds one of D3D9.dll's
// devices (another exe build).
static IDirect3DDevice9* GetGameD3D9Device()
{
   const auto in_module = [](const void* address, HMODULE module)
   {
      HMODULE owner = nullptr;
      return address && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &owner) && owner == module;
   };
   const auto* const global = reinterpret_cast<IDirect3DDevice9* const*>(0xC587BC);
   const HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
   if (!d3d9 || !in_module(global, GetModuleHandleW(nullptr)))
      return nullptr;
   IDirect3DDevice9* const device = *global;
   MEMORY_BASIC_INFORMATION info;
   if (!device || VirtualQuery(device, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT || (info.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) == 0)
      return nullptr;
   void* const* const vtable = *reinterpret_cast<void* const* const*>(device);
   return (in_module(vtable, d3d9) && in_module(vtable[D3D9StateFilter::SLOT_SET_RENDER_STATE], d3d9) && in_module(vtable[D3D9StateFilter::SLOT_SET_PIXEL_SHADER_CONSTANT_F], d3d9)) ? device : nullptr;
}

struct TheWitcherGameDeviceData final : public GameDeviceData
{
   // ---- DLAA / FSR Native AA / Luma TAA with motion vectors and jitter from patched shaders (Core's "SceneMotionVectors", one
   // per-draw buffer: dgVoodoo's vc4) ----
   // DLSS and FSR run in the x64 helper of Core's SR bridge (the game is 32-bit, see "SRBridge.h"), Luma TAA in process.
   // "IsSRActive", taken at present: Core's "Super Resolution" selection changes after it, mid frame for the draws
   bool sr_active = false;
   // The game's MSAA is on: the last opened scene's depth is multisampled (kept through frames without a scene). Its scene gets no
   // motion vectors, so no upscaler, SMAA T2x nor jitter (shown in the settings); SMAA and RCAS run on it.
   bool msaa = false;
   // The upscaler's output and SMAA T2x's resolve go back into the scene without its alpha (additive blends leave values above 1
   // there, which the post passes read); the upscaler's drawn from this view of it
   com_ptr<ID3D11BlendState> sr_rgb_blend_state;
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;

   // Core's "DrawBloom" output (its chain is device_data.bloom), drawn at the brightpass and bound at the glow composite; reset
   // at every present
   com_ptr<ID3D11ShaderResourceView> srv_luma_bloom;

   // SMAA T2x (see "DrawSMAAOnScene"), set at present for the whole frame like "sr_active". The scene jitters only after a frame
   // that resolved ("t2x_phase", -1 for none).
   bool t2x_active = false;
   int t2x_phase = -1;
   SMAAT2xFrames t2x_frames;

   // Motion vectors and jitter this frame (an upscaler, SMAA T2x or the DEV toggle, set at present) and their state machine (Core's)
   SceneMotionVectors::State mv;
   bool scene_active = false;      // The scene's start and end are tracked this frame: motion vectors, or SMAA (set at present)
   float sr_vert_fov = 1.0471976f; // FSR's vertical FOV (radians): the last camera's, 60 degrees until one is seen
   // The fill's view of the scene depth ("mv.depth"): of the resource itself if it's shader readable, else of a copy of it taken
   // before each fill
   com_ptr<ID3D11Texture2D> mv_depth_copy;
   com_ptr<ID3D11ShaderResourceView> mv_depth_srv;
   com_ptr<ID3D11Resource> mv_depth_srv_source; // The scene depth "mv_depth_srv" was made for
   // The canvas copies the first post pass reads (dgVoodoo's StretchRect blits into the effect's textures, before it; depthoffield
   // reads two): the upscaler's (or SMAA's) output goes there too
   std::vector<com_ptr<ID3D11Resource>> mv_scene_copies;

   // ---- SMAA (ME1's, at the scene end, see "DrawSMAAOnScene") ----
   // The last snapshot's size (the resources below follow it)
   uint32_t smaa_w = 0, smaa_h = 0;
   uint32_t smaa_idle_frames = 0;     // Presents since SMAA last ran
   uint32_t snapshot_idle_frames = 0; // Presents since SMAA or RCAS last took the snapshot
   // Metrics (b1: 1/w, 1/h, w, h, predication scale) and the predication tolerance (b0 of the depth edges CS)
   com_ptr<ID3D11Buffer> smaa_metrics_buffer;
   com_ptr<ID3D11Buffer> smaa_predication_buffer;
   // A snapshot of the scene (see "SnapshotScene"): SMAA and RCAS write the scene, so they sample this copy
   com_ptr<ID3D11Texture2D> smaa_input;
   com_ptr<ID3D11ShaderResourceView> smaa_input_srv;
   com_ptr<ID3D11RenderTargetView> smaa_input_rtv; // Unused: makes it a render target, for Luma MSAA's resolve into it
   // The predication mask (R16F edge-ness from the scene depth)
   TextureViews smaa_predication;

   // ---- UI (UI_DRAW_TYPE 2, see "DrawDisplayMap"), reset at every present ----
   // A game draw with the output sized depth bound: the world. The main menu, loading screens and videos draw none before the GUI.
   bool world_drawn = false;
   // CGuiMan::Render's depth clear came after the world: the display map runs at the next draw into the canvas
   bool display_map_pending = false;
   // The display map ran: what draws after it is GUI, and the present blit only copies
   bool display_mapped = false;

#if DEVELOPMENT
   // The scene end's per frame state for the MCP and the DEV panel (the last complete frame's shown; Core's counts are "mv.last_stats")
   struct SceneStats
   {
      uint32_t smaa = 0, smaa_predication = 0, camera = 0, depth_copied = 0, scene_copies = 0;
      uint32_t ui_clears = 0, display_maps = 0, hidden_ui_draws = 0;
      uint32_t msaa_resolves = 0, msaa_coverage = 0; // Luma MSAA's weighted resolves and alpha to coverage draws
      float near_plane = 0.f, far_plane = 0.f;       // The upscaler's, from the camera's projection (0: none found)
   };
   SceneStats scene_stats, last_scene_stats;
#endif
};

class TheWitcherGame final : public Game
{
   static TheWitcherGameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<TheWitcherGameDeviceData*>(device_data.game);
   }

   // An upscaler is picked and hasn't failed. Fixed for the whole frame (see "OnPresent"): a selection made after the motion vector
   // state was set would otherwise run the upscaler on mixed state.
   static bool IsSRActive(DeviceData& device_data)
   {
      return GetGameDeviceData(device_data).sr_active;
   }

   static constexpr uint8_t kNoRegister = 255;

   // The view projection a draw's world view projection holds (column vector rows): product * inverse(world), the world's 3 rows
   // completed by (0, 0, 0, 1)
   static Math::Matrix44D RemoveWorld(const std::vector<uint8_t>& constants, UINT product_offset, UINT world_offset)
   {
      Math::Matrix44D world;
      world.SetIdentity();
      std::copy_n(reinterpret_cast<const float*>(constants.data() + world_offset), 12, world.GetData());
      world.Invert();
      return SceneMotionVectors::ReadMatrix(constants, product_offset) * world;
   }

   // The game's motion vector state for Core's buffer and bind events, null before the device data exists
   static SceneMotionVectors::State* GetSceneMotionVectors(reshade::api::device* device)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      return ((device_data && device_data->game) ? &GetGameDeviceData(*device_data).mv : nullptr);
   }

   // The fill's view of the scene depth ("mv_depth_srv"): the depth itself if shader readable, else a copy of it, taken now. False
   // without one.
   static bool UpdateSceneDepthView(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      com_ptr<ID3D11Texture2D> depth_texture;
      D3D11_TEXTURE2D_DESC depth_desc = {};
      if (gd.mv.depth && SUCCEEDED(gd.mv.depth->QueryInterface(&depth_texture)))
      {
         depth_texture->GetDesc(&depth_desc);
      }
      const bool readable = (depth_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
      if (gd.mv_depth_srv_source != gd.mv.depth)
      {
         gd.mv_depth_srv.reset();
         gd.mv_depth_copy.reset();
         gd.mv_depth_srv_source = gd.mv.depth;
         if (depth_texture && depth_desc.SampleDesc.Count == 1 && (depth_desc.Format == DXGI_FORMAT_R24G8_TYPELESS || depth_desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS || depth_desc.Format == DXGI_FORMAT_R32_TYPELESS))
         {
            if (!readable)
            {
               D3D11_TEXTURE2D_DESC copy_desc = depth_desc;
               copy_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
               copy_desc.MiscFlags = 0;
               copy_desc.CPUAccessFlags = 0;
               copy_desc.Usage = D3D11_USAGE_DEFAULT;
               native_device->CreateTexture2D(&copy_desc, nullptr, &gd.mv_depth_copy);
            }
            const DXGI_FORMAT srv_format = DXGI_FORMAT(reshade::api::format_to_default_typed(reshade::api::format(depth_desc.Format)));
            const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, srv_format, 0, 1);
            ID3D11Resource* const srv_resource = readable ? static_cast<ID3D11Resource*>(depth_texture.get()) : gd.mv_depth_copy.get();
            if (srv_resource)
            {
               native_device->CreateShaderResourceView(srv_resource, &srv_desc, &gd.mv_depth_srv);
            }
         }
      }
      if (gd.mv_depth_copy && gd.mv_depth_srv)
      {
         native_device_context->CopyResource(gd.mv_depth_copy.get(), gd.mv.depth.get());
      }
      return gd.mv_depth_srv != nullptr;
   }

   // The depth and camera motion fill ("Luma_Witcher_MotionVectorFill.hlsl") from the scene depth's view ("UpdateSceneDepthView"),
   // with the reactive masks if "write_reactive". The caller caches and restores the state. False if it didn't run.
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_reactive)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("Witcher Motion Vector Fill CS"));
      if (!fill_shader || !gd.mv.uav || !gd.mv.device_depth_uav || !gd.mv_depth_srv)
         return false;
      // No frame camera (no perspective scene draw wrote depth): zero camera motion
      Math::Matrix44D reprojection = gd.mv.reprojection;
      if (!gd.mv.camera)
      {
         reprojection.SetIdentity();
      }
      const CB::MotionVectorFillConstants constants = {
         .reprojection = reprojection,
         .jitter_ndc = {gd.mv.jitter_ndc[0], gd.mv.jitter_ndc[1]},
         .reactive_scale = g_sr_reactive_scale,
         .reactive_threshold = g_sr_reactive_threshold,
         .reactive_enabled = (write_reactive ? 1.f : 0.f),
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.mv.fill_buffer), &constants, sizeof(constants)))
         return false;
      // The depth and the motion vectors may be bound as targets (an SRV of a bound depth reads as null)
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      ID3D11Buffer* const buffer = gd.mv.fill_buffer.get();
      ID3D11ShaderResourceView* const srvs[2] = {gd.mv_depth_srv.get(), (write_reactive ? gd.mv.reactive_target_srv.get() : nullptr)};
      ID3D11UnorderedAccessView* const uavs[4] = {gd.mv.uav.get(), gd.mv.device_depth_uav.get(), (write_reactive ? gd.mv.reactive_uav.get() : nullptr), (write_reactive ? gd.mv.transparency_uav.get() : nullptr)};
      native_device_context->CSSetConstantBuffers(0, 1, &buffer);
      native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
      native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
      native_device_context->CSSetShader(fill_shader, nullptr, 0);
      native_device_context->Dispatch((gd.mv.scene_size.x + 7) / 8, (gd.mv.scene_size.y + 7) / 8, 1);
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
      static constexpr const char* log_tag = "Witcher MV";
      static constexpr MotionVectorPatch::Layout layout = MotionVectorPatches::layout;
      static constexpr auto cameras = MotionVectorPatches::cameras;
      static constexpr auto tie_break_rows = MotionVectorPatches::tie_break_rows;
      static constexpr auto frame_camera = MotionVectorPatches::frame_camera;
      static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)] = {"MV PS", "MV PS (mask)", "MV PS (mask)", "MV PS (blended)", "MV PS (blended, mask)", "Coverage PS", "", ""};
      static constexpr PixelShaderPatch blended_mask_patch = PixelShaderPatch::GAME_0;
      // With depth of field on, the "RenderWithDepth" techniques add the CoC at o1 to every material of the scene (measured)
      static constexpr uint32_t game_target_count = 4;
      // Aurora draws its opaque materials alpha blended (SRC_ALPHA / INV_SRC_ALPHA, alpha 1) with depth writes, and its lights' additive
      // second wave (SRC_ALPHA / ONE, 338 draws a frame) too: not reactive. Its translucents (glass, water, smoke) write no depth.
      static constexpr bool unmasked_depth_writes = true;

      // The canvas' fp16 mirror (the texture upgrades on). Filtered by the resource, not the view (dgVoodoo binds single-slice array
      // views).
      static bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& rtv_desc, const D3D11_TEXTURE2D_DESC& color_desc)
      {
         return rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && color_desc.ArraySize == 1 && color_desc.SampleDesc.Count == 1;
      }

      // The upscalers that read the reactive mask: FSR, Luma TAA and XeSS (its responsive pixel mask; DLSS's current presets ignore it).
      // The transparency & composition mask is FSR's only.
      static bool ReactiveMaskUsed(const DeviceData& device_data)
      {
         return g_sr_reactive_enable && static_cast<const TheWitcherGameDeviceData*>(device_data.game)->sr_active &&
                (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA || device_data.sr_type == SR::Type::XeSS);
      }

      // The unmatched alpha blended draws without depth writes (particles, smoke: their vertices are rewritten every frame) have the
      // camera motion only, not their own: they also write the reactive mask
      static bool MaskUnmatchedBlended(DeviceData& device_data)
      {
         return ReactiveMaskUsed(device_data);
      }

      static bool CanFill(DeviceData& device_data)
      {
         return HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("Witcher Motion Vector Fill CS"));
      }

      // Nearly every material draw blends (see "unmasked_depth_writes"): the texels no draw wrote get their camera motion before the
      // first one blends over the fill's marker
      static void FillMarkersBeforeBlend(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
      {
         if (UpdateSceneDepthView(native_device, native_device_context, device_data))
         {
            FillMotionVectors(native_device, native_device_context, device_data, /* write_reactive */ false);
         }
      }

      // A vertex shader's matrices from "VertexShaderRegisters.h", by its bytecode's hash (the one Core keys its shaders by: vertex shaders
      // aren't patched at creation). Column vectors. A world view projection takes the world as its tie-break, else the product
      // itself; a view and a projection (the _default___ family) take the world. False for a shader without either.
      static bool FindShaderMatrices(const uint8_t* code, size_t code_size, SceneMotionVectors::Camera* camera, SceneMotionVectors::TieBreakRow* tie_break)
      {
         const uint32_t hash = Shader::BinToHash(code, code_size);
         const VertexShaderRegisters::Entry* const registers = std::ranges::lower_bound(VertexShaderRegisters::entries, hash, {}, &VertexShaderRegisters::Entry::hash);
         if (registers == std::end(VertexShaderRegisters::entries) || registers->hash != hash)
            return false;
         constexpr auto row = [](uint8_t reg)
         { return uint32_t(reg) + MotionVectorPatches::object_row_offset; };
         if (registers->world_view_projection != kNoRegister)
         {
            *camera = {.type = SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION, .row = row(registers->world_view_projection)};
            *tie_break = {.row = row(registers->world != kNoRegister ? registers->world : registers->world_view_projection)};
            return true;
         }
         if (registers->view == kNoRegister || registers->projection == kNoRegister)
            return false;
         *camera = {.type = SceneMotionVectors::CameraType::VIEW_AND_PROJECTION, .row = row(registers->view), .projection_row = row(registers->projection)};
         *tie_break = {.row = (registers->world != kNoRegister ? row(registers->world) : 0u)};
         return true;
      }

      // Drawn with the frame's camera: product * inverse(world) within a relative 1e-4 of the frame's view projection (each draw's is
      // derived from its own matrices). Not the sky, which has its own projection, nor a shader without a world matrix (its tie-break
      // is its product).
      static bool DrawnWithFrameCamera(const std::vector<uint8_t>& constants, const SceneMotionVectors::PatchedShader<ID3D11VertexShader>& vertex_shader, const std::vector<uint8_t>& frame_camera)
      {
         if (vertex_shader.translation_offset == vertex_shader.camera_offset)
            return false;
         const Math::Matrix44D view_projection = RemoveWorld(constants, vertex_shader.camera_offset, vertex_shader.translation_offset);
         const Math::Matrix44D frame_view_projection = SceneMotionVectors::ReadMatrix(frame_camera, MotionVectorPatches::frame_camera.row * 16);
         double largest = 0.0, difference = 0.0;
         for (int i = 0; i < 16; i++)
         {
            largest = (std::max)(largest, std::abs(frame_view_projection.GetData()[i]));
            difference = (std::max)(difference, std::abs(frame_view_projection.GetData()[i] - view_projection.GetData()[i]));
         }
         return difference <= largest * 1e-4;
      }

      // A game pixel shader's "patch", from the bytecode its shader object was created with (with the output clamp, see
      // "PatchShaderBytecodeSync"); empty with "error" if it can't be patched
      static std::vector<uint8_t> PatchPixelShader(PixelShaderPatch patch, const uint8_t* code, size_t code_size, std::string* error)
      {
         switch (patch)
         {
         case PixelShaderPatch::MOTION_VECTORS:
            return MotionVectorPatch::PatchPixelShader(code, code_size, layout, error, /* targets_only */ true);
         case PixelShaderPatch::MASK_ALPHA:
         case PixelShaderPatch::MASK_ADDITIVE:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, layout, MotionVectorPatches::reactive_slot,
               (patch == PixelShaderPatch::MASK_ADDITIVE ? MotionVectorPatch::ReactiveMode::ADDITIVE : MotionVectorPatch::ReactiveMode::ALPHA), error);
         case PixelShaderPatch::BLENDED:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, layout, UINT32_MAX, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         case blended_mask_patch:
            return MotionVectorPatch::PatchPixelShaderReactive(code, code_size, layout, MotionVectorPatches::reactive_slot, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, error);
         case COVERAGE_PATCH:
            // Offline, on the shader dump: all 90 ps_5_0 alpha tests patch (inward only)
            return CoveragePatch::PatchPixelShader(code, code_size, error, 0.f, /* alpha_ref */ true);
         default:
            *error = "unused patch";
            return {};
         }
      }
   };

   // Opens the scene at the frame's first mesh draw into output sized depth (the half resolution water reflection draws before it):
   // takes the scene depth, rolls the last frame's camera and objects over and picks the jitter the whole scene draws with. Once per
   // present (the HUD and later passes never reopen it). With SMAA alone too (no jitter), for the scene's end.
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash, ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      const uint2 depth_size = GetViewTextureSize(dsv);
      if (depth_size.x != uint32_t(device_data.output_resolution.x) || depth_size.y != uint32_t(device_data.output_resolution.y))
         return;
      D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc;
      dsv->GetDesc(&dsv_desc);
      // Also this frame: "sr_active" and "t2x_active" follow it from the next present
      const bool msaa = dsv_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS || dsv_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY;
      if (!std::exchange(gd.msaa, msaa) && msaa)
      {
         reshade::log::message(reshade::log::level::warning, "[Witcher] The game's MSAA is on: DLAA, FSR, XeSS, Luma TAA and SMAA T2x stay off until Anti-aliasing is off in the game's options");
      }
      if (gd.mv.active && !SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash).shader)
         return;
      // Halton (2, 3) over the upscaler's phase count. None until the upscaler is ready (the bridge's helper starting shows the scene as
      // it is).
      const SR::InstanceData* sr_instance_data = (IsSRActive(device_data) && !gd.msaa) ? device_data.GetSRInstanceData() : nullptr;
      if (sr_instance_data && !sr_implementations[device_data.sr_type]->IsReady(sr_instance_data))
      {
         sr_instance_data = nullptr;
      }
      std::array<float, 2> jitter = ((sr_instance_data || g_mv_force_jitter) ? GetSRJitter(device_data, sr_instance_data) : std::array<float, 2>{});
      // SMAA T2x: its two phase jitter instead (see "SMAAT2xFrames::JitterShift")
      gd.t2x_phase = gd.t2x_frames.Phase(gd.t2x_active && !gd.msaa, cb_luma_global_settings.FrameIndex);
      if (gd.t2x_phase >= 0)
      {
         const float shift = SMAAT2xFrames::JitterShift(gd.t2x_phase);
         jitter = {shift, shift};
      }
      // Failed: no jitter on the scene draws either, no motion vectors this frame
      if (!SceneMotionVectors::BeginFrame(&gd.mv, native_device, native_device_context, dsv, depth_size, jitter))
      {
         gd.t2x_phase = -1;
      }
   }

   // The frame's camera ("MotionVectorPatches::frame_camera"), which no draw reads alone: the view projection (column vectors) of the
   // scene's first draw writing the scene depth with a perspective (the sky draws without depth writes, maybe with its own projection;
   // a screen space draw's identity or orthographic one would feed the fill and FSR, MELE's trap), from its vc4: world view projection
   // * inverse(world), or projection * view (the _default___ family multiplies them in the shader). Before its motion vector draw.
   static void TakeFrameCamera(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash, ID3D11DepthStencilView* dsv)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (gd.mv.camera || !dsv || !gd.mv.bound_states.DepthWritten(native_device_context))
         return;
      com_ptr<ID3D11Resource> depth;
      dsv->GetResource(&depth);
      ID3D11Buffer* const object_buffer = gd.mv.bound_states.ObjectBuffer(native_device_context);
      if (depth != gd.mv.depth || !object_buffer)
         return;
      const auto& vertex_shader = SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash);
      const std::vector<uint8_t>* const constants = gd.mv.constants.Latest(gd.mv.constants.Register(object_buffer));
      if (!vertex_shader.shader || !constants || constants->size() < vertex_shader.camera_end || constants->size() < vertex_shader.translation_offset + sizeof(PatchedDraws::ObjectTransform))
         return;
      Math::Matrix44D view_projection;
      switch (vertex_shader.camera_type)
      {
      case SceneMotionVectors::CameraType::WORLD_VIEW_PROJECTION:
         if (vertex_shader.translation_offset == vertex_shader.camera_offset)
            return;
         view_projection = RemoveWorld(*constants, vertex_shader.camera_offset, vertex_shader.translation_offset);
         break;
      case SceneMotionVectors::CameraType::VIEW_AND_PROJECTION:
         view_projection = SceneMotionVectors::ReadMatrix(*constants, vertex_shader.projection_offset) * SceneMotionVectors::ReadMatrix(*constants, vertex_shader.camera_offset);
         break;
      default:
         return;
      }
      // Column vector rows: clip w is row 3
      if (const double* const m = view_projection.GetData(); std::abs(m[12]) + std::abs(m[13]) + std::abs(m[14]) < 0.5)
         return;
      constexpr UINT offset = MotionVectorPatches::frame_camera.row * 16;
      auto camera = std::make_shared<std::vector<uint8_t>>(offset + SceneMotionVectors::CAMERA_SIZE);
      SceneMotionVectors::WriteMatrix(camera.get(), offset, view_projection);
      SceneMotionVectors::SetFrameCamera<MotionVectorGame>(&gd.mv, std::move(camera));
   }

   // DLAA, FSR 3 Native AA, XeSS or Luma TAA on the jittered scene, its depth (the fill's copy) and the motion vectors; the result goes
   // back into the scene's color, its alpha kept. False if it didn't draw (missing input, or the upscaler failed). "reactive_mask": the
   // fill wrote this scene's masks.
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool reactive_mask)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
      if (!gd.mv.texture || !gd.mv.device_depth || !gd.mv.scene_color || !gd.mv.scene_rtv || !copy_vs || !copy_ps)
         return false;
      com_ptr<ID3D11Texture2D> scene;
      if (FAILED(gd.mv.scene_color->QueryInterface(&scene)))
         return false;
      D3D11_TEXTURE2D_DESC scene_desc;
      scene->GetDesc(&scene_desc);
      if (!device_data.GetSRInstanceData())
         return false;

      EnsureSRTextures(native_device, &device_data, uint2{scene_desc.Width, scene_desc.Height}, std::addressof(gd.sr_output_srv));
      if (!device_data.sr_output_color || !gd.sr_output_srv)
      {
         device_data.sr_suppressed = true; // Until the upscaler is picked again
         return false;
      }
      if (!gd.sr_rgb_blend_state)
         return false;

      // The real exposure, never the upscalers' auto exposure. The game has no eye adaptation and the canvas is already exposed
      // (1 = paper white), so it's the grade's Exposure, which the display map applies in linear after the upscaler, here in the
      // canvas' gamma 2.2 encoding the upscaler sees.
      const bool exposure_created = !device_data.sr_exposure;
      if (exposure_created && FAILED(SRBridge::CreateSharableTexture(native_device, CD3D11_TEXTURE2D_DESC(DXGI_FORMAT_R32_FLOAT, 1, 1, 1, 1, D3D11_BIND_SHADER_RESOURCE), &device_data.sr_exposure)))
      {
         device_data.sr_suppressed = true; // Until the upscaler is picked again
         return false;
      }
      const bool grade_exposure = GetShaderDefineCompiledNumericalValue(char_ptr_crc32("TONEMAP_TYPE")) >= 1;
      if (const float exposure = (grade_exposure ? std::pow(cb_luma_global_settings.GameSettings.Exposure, 1.f / 2.2f) : 1.f); exposure_created || exposure != device_data.sr_exposure_texture_value)
      {
         native_device_context->UpdateSubresource(device_data.sr_exposure.get(), 0, nullptr, &exposure, sizeof(exposure), sizeof(exposure));
         device_data.sr_exposure_texture_value = exposure;
      }

      SR::SettingsData settings_data;
      settings_data.output_width = scene_desc.Width;
      settings_data.output_height = scene_desc.Height;
      settings_data.render_width = scene_desc.Width;
      settings_data.render_height = scene_desc.Height;
      settings_data.hdr = true;
      // The motion vectors are UV deltas, previous minus current
      settings_data.mvs_x_scale = float(scene_desc.Width);
      settings_data.mvs_y_scale = float(scene_desc.Height);
      settings_data.auto_exposure = false;
      settings_data.exposure_texture = true;
      settings_data.render_preset = dlss_render_preset;
      // XeSS takes its responsive pixel mask from context creation on, so every draw then passes one (last scene's if the fill skipped
      // this one's)
      settings_data.reactive_mask = device_data.sr_type == SR::Type::XeSS && MotionVectorGame::ReactiveMaskUsed(device_data) && gd.mv.reactive;

      SR::SuperResolutionImpl::DrawData draw_data;
      draw_data.source_color = scene.get();
      draw_data.output_color = device_data.sr_output_color.get();
      draw_data.motion_vectors = gd.mv.texture.get();
      draw_data.depth_buffer = gd.mv.device_depth.get();
      draw_data.exposure = device_data.sr_exposure.get();
      // The reactive masks (FSR, Luma TAA and XeSS; DLSS ignores them)
      draw_data.bias_mask = ((reactive_mask || settings_data.reactive_mask) ? gd.mv.reactive.get() : nullptr);
      draw_data.transparency_alpha = (reactive_mask ? gd.mv.transparency.get() : nullptr);
      // As applied (pixels, +y down)
      draw_data.jitter_x = gd.mv.jitter[0];
      draw_data.jitter_y = gd.mv.jitter[1];
      draw_data.reset = device_data.force_reset_sr;
      // FSR and frame generation need the camera (column vectors), menus have none. FSR errors on a 0 FOV: a frame without a camera keeps the last one.
      if (gd.mv.camera)
      {
         draw_data.camera = SR::Camera::FromViewProjection(reinterpret_cast<const float*>(gd.mv.camera->data() + MotionVectorPatches::frame_camera.row * 16), /*row_vectors*/ false);
         if (draw_data.camera)
         {
            gd.sr_vert_fov = draw_data.camera->vert_fov;
         }
      }
      draw_data.vert_fov = gd.sr_vert_fov;
#if DEVELOPMENT
      gd.scene_stats.near_plane = (draw_data.camera ? draw_data.camera->near_plane : 0.f);
      gd.scene_stats.far_plane = (draw_data.camera ? draw_data.camera->far_plane : 0.f);
#endif
      const SRDrawResult result = DrawSR(native_device_context, device_data, settings_data, draw_data);
      if (result == SRDrawResult::SKIPPED)
         return false;
      if (result == SRDrawResult::FAILED)
      {
         device_data.sr_suppressed = true; // Until the upscaler is picked again
         return false;
      }
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.sr_rgb_blend_state.get(), nullptr, copy_vs, copy_ps, gd.sr_output_srv.get(), gd.mv.scene_rtv.get(), scene_desc.Width, scene_desc.Height);
      // Not while the bridge's helper starts (the color copied as it is): the next frame resets
      device_data.has_drawn_sr = result == SRDrawResult::DRAWN;
      return true;
   }

   // Copies "source" into the single sampled "dest" of its size. With the game's MSAA ("source" multisampled) CopyResource fails
   // silently: a resolve, as "format" (typed), Luma MSAA's weighted one if "dest" is a render target (as the game's resolves).
   static void CopyOrResolve(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const DeviceData& device_data, ID3D11Resource* dest, ID3D11Texture2D* source, DXGI_FORMAT format)
   {
      D3D11_TEXTURE2D_DESC source_desc;
      source->GetDesc(&source_desc);
      if (source_desc.SampleDesc.Count <= 1)
      {
         native_device_context->CopyResource(dest, source);
         return;
      }
      if (g_msaa_resolve_enable)
      {
         // Held through the draw so a shader reload can't release them mid-use
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (DrawMSAAResolve(native_device, native_device_context, device_data, source, dest, format))
            return;
      }
      native_device_context->ResolveSubresource(dest, 0, source, 0, format);
   }

   // Copies the scene into "smaa_input" (the scene's size and format, resolved with the game's MSAA). False if it couldn't.
   static bool SnapshotScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      com_ptr<ID3D11Texture2D> scene;
      if (!gd.mv.scene_color || FAILED(gd.mv.scene_color->QueryInterface(&scene)))
         return false;
      D3D11_TEXTURE2D_DESC scene_desc;
      scene->GetDesc(&scene_desc);
      gd.smaa_w = scene_desc.Width;
      gd.smaa_h = scene_desc.Height;
      gd.snapshot_idle_frames = 0;
      if (!EnsureFrameCopy(native_device, scene_desc, scene_desc.Format, std::addressof(gd.smaa_input), std::addressof(gd.smaa_input_srv), std::addressof(gd.smaa_input_rtv)))
         return false;
      CopyOrResolve(native_device, native_device_context, device_data, gd.smaa_input.get(), scene.get(), scene_desc.Format);
      return true;
   }

   // SMAA ULTRA on the scene (the post passes then see it antialiased, the UI draws after), predicated by the scene depth's edges
   // ("Luma_Witcher_DepthEdges.hlsl"). ME1's "RunPostFinalGradeSMAA" without RCAS. With T2x, and this frame's motion vectors
   // ("velocity_filled"), Mirror's Edge's: SMAA into this frame's linear target with the velocity, then the resolve with the
   // previous frame into the scene; without them this frame is 1x and the next one doesn't jitter. False if it didn't draw.
   static bool DrawSMAAOnScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool velocity_filled)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.smaa_idle_frames = 0;
      // Shader readiness (async loader, DEV live reload): skip SMAA this frame if one is missing
      if (!HasSMAAShaders(device_data))
         return false;

      if (!SnapshotScene(native_device, native_device_context, device_data))
         return false;
      const uint2 size = {gd.smaa_w, gd.smaa_h};

      // Scale and mask fall back together: 2 with a null mask raises the threshold frame wide. The CS maps texels 1:1.
      auto* const predication_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("Witcher Depth Edges CS"));
      bool predication = g_smaa_predication && predication_shader && gd.mv_depth_srv && GetViewTextureSize(gd.mv_depth_srv.get()) == uint2{size.x, size.y};
      const float tolerance[4] = {g_smaa_pred_tolerance, 0.f, 0.f, 0.f};
      predication = predication && EnsureTextureViews(native_device, size, DXGI_FORMAT_R16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd.smaa_predication) && PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.smaa_predication_buffer), tolerance, sizeof(tolerance));

      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const t2x_weight_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Witcher SMAA T2x Blending Weight Calculation PS"));
      auto* const t2x_blend_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Witcher SMAA T2x Neighborhood Blending PS"));
      auto* const t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Witcher SMAA T2x Resolve PS"));
      bool t2x = gd.t2x_active && velocity_filled && gd.mv.srv && gd.sr_rgb_blend_state && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps && copy_vs && GetViewTextureSize(gd.mv.srv.get()) == size;
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      bool t2x_history = gd.t2x_frames.HasHistory(frame_index);
      if (t2x)
      {
         t2x = gd.t2x_frames.Ensure(native_device, size, &t2x_history);
      }

      // b1: the metrics, the predication threshold scale and T2x's subsample indices for the jitter phase (see "OpenScene"), 0 for 1x
      const float subsample_indices = SMAAT2xFrames::SubsampleIndices(t2x ? gd.t2x_phase : -1);
      const CB::SmaaMetrics metrics = {
         .rt_metrics = {1.f / float(size.x), 1.f / float(size.y), float(size.x), float(size.y)},
         .predication = {(predication ? 2.f : 1.f), 0.f, 0.f, 0.f},
         .subsample_indices = {subsample_indices, subsample_indices, subsample_indices, 0.f},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.smaa_metrics_buffer), &metrics, sizeof(metrics)))
         return false;
#if DEVELOPMENT
      gd.scene_stats.smaa = true;
      gd.scene_stats.smaa_predication = predication;
#endif

      if (predication)
      {
         ID3D11ShaderResourceView* const srv = gd.mv_depth_srv.get();
         ID3D11UnorderedAccessView* const uav = gd.smaa_predication.uav.get();
         ID3D11Buffer* const buffer = gd.smaa_predication_buffer.get();
         native_device_context->CSSetShaderResources(0, 1, &srv);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
         native_device_context->CSSetConstantBuffers(0, 1, &buffer);
         native_device_context->CSSetShader(predication_shader, nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         ID3D11ShaderResourceView* const null_srv = nullptr;
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         native_device_context->CSSetShaderResources(0, 1, &null_srv);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
      }
#if DEVELOPMENT
      // Calibration aid: predication's effect is the absence of smearing, which the eye misjudges; judge the mask instead (red)
      if (predication && g_smaa_pred_debug)
      {
         auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
         if (copy_vs && copy_ps)
         {
            DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, copy_ps, gd.smaa_predication.srv.get(), gd.mv.scene_rtv.get(), size.x, size.y, false);
            return true;
         }
      }
#endif

      // Writing the scene is safe: the chain samples the snapshot, never the scene itself
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = gd.mv.srv.get()};
      DrawSMAA(native_device, native_device_context, device_data, (t2x ? gd.t2x_frames.rtvs[frame_index & 1].get() : gd.mv.scene_rtv.get()), gd.smaa_input_srv.get(), gd.smaa_input_srv.get(),
         predication ? gd.smaa_predication.srv.get() : nullptr, gd.smaa_metrics_buffer.get(), t2x ? &t2x_passes : nullptr);
      if (t2x)
      {
         // The resolve reads the metrics at b1 too. The caller restores the state.
         ID3D11Buffer* const metrics_buffer = gd.smaa_metrics_buffer.get();
         native_device_context->PSSetConstantBuffers(1, 1, &metrics_buffer);
         gd.t2x_frames.Resolve(native_device_context, device_data, copy_vs, t2x_resolve_ps, gd.mv.srv.get(), gd.mv.scene_rtv.get(), size, gd.sr_rgb_blend_state.get(), t2x_history, frame_index);
      }
      return true;
   }

   // Ends the scene at its first post pass (or the depth clear before the UI), before that pass reads the scene: the depth copy and
   // the fill (the last camera motion, the depth, the reactive masks, see "Luma_Witcher_MotionVectorFill.hlsl"), then the upscaler;
   // SMAA if the upscaler didn't draw; RCAS
   static void EndScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.mv.scene_open = false;
      gd.mv.scene_done = true;
      const bool fill = std::exchange(gd.mv.fill_pending, false); // After a motion vector draw, else nothing to fill or upscale
      if ((!fill && !g_smaa_enable) || !gd.mv.scene_rtv)
         return;
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The scene depth may be bound (as the motion vectors are): unbound before it's read
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      UpdateSceneDepthView(native_device, native_device_context, device_data);
#if DEVELOPMENT
      gd.scene_stats.depth_copied = gd.mv_depth_copy != nullptr;
      gd.scene_stats.camera = gd.mv.camera != nullptr;
      gd.scene_stats.scene_copies = uint32_t(gd.mv_scene_copies.size());
#endif

      // The reactive and transparency & composition masks, written by the fill from what the alpha blended draws wrote
      const bool write_reactive = MotionVectorGame::ReactiveMaskUsed(device_data) && gd.mv.reactive_target_srv &&
                                  SceneMotionVectors::EnsureReactiveMasks(&gd.mv, native_device, native_device_context, gd.mv.scene_size, /* previous */ false);
      const bool filled = fill && FillMotionVectors(native_device, native_device_context, device_data, write_reactive);
      // The upscaler's depth comes from the fill
      bool scene_written = false;
      if (IsSRActive(device_data) && filled)
      {
         scene_written = DrawUpscaler(native_device, native_device_context, device_data, write_reactive);
#if DEVELOPMENT
         gd.mv.stats.sr_draws += scene_written;
#endif
      }
      // Also while the bridge's helper starts (the upscaler then passes the color through)
      if (g_smaa_enable && !device_data.has_drawn_sr)
      {
         scene_written = DrawSMAAOnScene(native_device, native_device_context, device_data, filled) || scene_written;
      }
      // Sharpens what one of them antialiased. From a snapshot, as RCAS writes its alpha (the source's) and the scene keeps its own.
      if (scene_written && g_rcas_sharpness > 0.f && PrepareRCAS(native_device, device_data) && SnapshotScene(native_device, native_device_context, device_data))
      {
         DrawRCAS(native_device_context, device_data, gd.smaa_input_srv.get(), gd.mv.scene_rtv.get(), g_rcas_sharpness);
      }
      com_ptr<ID3D11Texture2D> scene;
      if (scene_written && SUCCEEDED(gd.mv.scene_color->QueryInterface(&scene)))
      {
         D3D11_TEXTURE2D_DESC scene_desc;
         scene->GetDesc(&scene_desc);
         for (const auto& copy : gd.mv_scene_copies)
         {
            CopyOrResolve(native_device, native_device_context, device_data, copy.get(), scene.get(), scene_desc.Format);
         }
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

   // UI_DRAW_TYPE 2: the HDR display map in place on the canvas ("canvas_rtv") where the GUI starts, from a copy of it
   // ("Luma_Witcher_DisplayMap.hlsl", pre-scaled by Game/UI paper white). The GUI then blends onto the mapped scene as vanilla, and the
   // present blit only copies. The copy is SMAA's snapshot, idle once the scene ended. False if it didn't draw.
   static bool DrawDisplayMap(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, ID3D11RenderTargetView* canvas_rtv)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const display_map_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Witcher Display Map PS"));
      com_ptr<ID3D11Resource> canvas;
      canvas_rtv->GetResource(&canvas);
      com_ptr<ID3D11Texture2D> canvas_texture;
      if (!copy_vs || !display_map_ps || FAILED(canvas->QueryInterface(&canvas_texture)))
         return false;
      D3D11_TEXTURE2D_DESC canvas_desc;
      canvas_texture->GetDesc(&canvas_desc);
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      canvas_rtv->GetDesc(&rtv_desc);
      gd.snapshot_idle_frames = 0;
      if (!EnsureFrameCopy(native_device, canvas_desc, rtv_desc.Format, std::addressof(gd.smaa_input), std::addressof(gd.smaa_input_srv), std::addressof(gd.smaa_input_rtv)))
         return false;
      CopyOrResolve(native_device, native_device_context, device_data, gd.smaa_input.get(), canvas_texture.get(), rtv_desc.Format);
      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData);
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, display_map_ps,
         gd.smaa_input_srv.get(), canvas_rtv, canvas_desc.Width, canvas_desc.Height);
      graphics_state.Restore(native_device_context);
      MarkUIStart(native_device_context, device_data, canvas_rtv); // Before the GUI's first draw
      return true;
   }

   // CGuiMan::Render (0x9BA730) starts with a depth only clear to 1 of the canvas depth: after the world, everything up to the present
   // blit is GUI, 3D GUI models included (they draw with that depth). Frames without post passes: the scene ends at any clear of its
   // depth (the 3D HUD medallion draws with it).
   static bool OnClearDepthStencilView(reshade::api::command_list* cmd_list, reshade::api::resource_view dsv, const float* depth, const uint8_t* stencil, uint32_t rect_count, const reshade::api::rect* rects)
   {
      if (!depth)
         return false;
      reshade::api::device* const device = cmd_list->get_device();
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return false;
      auto& gd = GetGameDeviceData(*device_data);
      auto* const native_device_context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
      if (native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
         return false;
      auto* const native_dsv = reinterpret_cast<ID3D11DepthStencilView*>(dsv.handle);
      if (gd.world_drawn && !gd.display_mapped && !stencil && *depth == 1.f &&
          GetViewTextureSize(native_dsv) == uint2{uint32_t(device_data->output_resolution.x), uint32_t(device_data->output_resolution.y)})
      {
         gd.display_map_pending = true;
#if DEVELOPMENT
         gd.scene_stats.ui_clears++;
#endif
      }
      if (!gd.scene_active || !gd.mv.scene_open)
         return false;
      com_ptr<ID3D11Resource> cleared;
      native_dsv->GetResource(&cleared);
      if (cleared != gd.mv.depth)
         return false;
#if DEVELOPMENT
      gd.mv.stats.ended_by = 1;
#endif
      gd.mv_scene_copies.clear();
      EndScene(reinterpret_cast<ID3D11Device*>(device->get_native()), native_device_context, *device_data);
      return false;
   }

public:
   // "OutputClamp::PatchOutputClamp" on every game pixel shader (Core then rebuilds the container around the returned program body)
   std::unique_ptr<std::byte[]> PatchShaderBytecodeSync(const std::byte* code, size_t& size, reshade::api::pipeline_subobject_type type, uint64_t shader_hash, const std::byte* shader_object, size_t shader_object_size) override
   {
      if (type != reshade::api::pipeline_subobject_type::pixel_shader || !shader_object)
         return nullptr;
      std::vector<DXBC::Chunk> chunks;
      if (!DXBC::ReadChunks(reinterpret_cast<const uint8_t*>(shader_object), shader_object_size, &chunks))
         return nullptr;
      DXBC::Chunk* const program = DXBC::FindChunk(&chunks, DXBC::FourCC("SHEX"), DXBC::FourCC("SHDR"));
      if (!program || !OutputClamp::PatchOutputClamp(program, uint32_t(shader_hash)))
         return nullptr;
      // The program body, after its version and length tokens
      size = program->data.size() - 8;
      auto new_code = std::make_unique<std::byte[]>(size);
      std::memcpy(new_code.get(), program->data.data() + 8, size);
      return new_code;
   }

   void OnInit(bool async) override
   {
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"mv_enable", &g_mv_enable}, {"mv_force_jitter", &g_mv_force_jitter}, {"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"smaa_predication", &g_smaa_predication},
         {"smaa_pred_debug", &g_smaa_pred_debug}, {"sr_reactive_enable", &g_sr_reactive_enable}, {"msaa_resolve_enable", &g_msaa_resolve_enable}, {"msaa_coverage_enable", &g_msaa_coverage_enable}, { "d3d9_state_filter",
            &D3D9StateFilter::enabled }});
      Mcp::RegisterInts({{"mv_debug_view", &g_mv_debug_view, MV_DEBUG_VIEW_OFF, MV_DEBUG_VIEW_FIRST_MASK + 1}});
      Mcp::RegisterValues({{"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}, {"smaa_pred_tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f},
         {"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"exposure", &cb_luma_global_settings.GameSettings.Exposure, 0.f, 2.f}, {"contrast", &cb_luma_global_settings.GameSettings.Contrast, 0.f, 2.f},
         {"saturation", &cb_luma_global_settings.GameSettings.Saturation, 0.f, 2.f}, {"highlights_desaturation", &cb_luma_global_settings.GameSettings.HighlightsDesaturation, 0.f, 1.f},
         {"bloom.intensity", &cb_luma_global_settings.GameSettings.BloomIntensity, 0.f, 2.f}});
      // The game's ramps the hook kept off the OS (the exponent is in the settings buffer)
      Mcp::RegisterCounters({{ "gamma.swallowed",
         &GammaRamp::swallowed }});
      // The D3D9 state calls the filter forwarded to dgVoodoo and dropped last frame, per method
      for (uint32_t method = 0; method < D3D9StateFilter::METHODS; method++)
      {
         Mcp::RegisterCounters({{D3D9StateFilter::METHOD_COUNTER_NAMES[method][0], &D3D9StateFilter::last_forwarded[method]}, { D3D9StateFilter::METHOD_COUNTER_NAMES[method][1],
                                   &D3D9StateFilter::last_dropped[method] }});
      }
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("mv.velocity", mv.texture),
         MCP_GAME_TEXTURE("mv.depth", mv.device_depth),
         MCP_GAME_TEXTURE("sr.reactive", mv.reactive),
         MCP_GAME_TEXTURE("sr.transparency", mv.transparency),
         MCP_GAME_TEXTURE("sr.draws_mask", mv.reactive_target),
         MCP_GAME_TEXTURE("bloom.mip0", srv_luma_bloom)});
      Mcp::RegisterMirroredToggle("luma_bloom_enable", &g_luma_bloom_enable, &cb_luma_global_settings.GameSettings.LumaBloomEnable);
      Mcp::RegisterShaderTags("bloom_brightpass", kGlowBrightpassHashes);
      Mcp::RegisterShaderTags("bloom_composite", kGlowCompositeHashes);
#endif

      // The canvas stays gamma encoded (1 = paper white) up to the present blit replacement, which does the HDR display map.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1'); // Gamma 2.2 in and out, as ME1/TW2 under the same wrapper
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      // The display map runs where the GUI starts, pre-scaled by Game/UI paper white ("DrawDisplayMap"); the GUI blends onto the canvas
      // as vanilla. Frames without a world (main menu, loading screens, videos) are mapped whole in the present blit, at game paper white.
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // The translated shaders bind b0-b4 only (every dgVoodoo 2.87.3 translation of the game's .bfx blobs,
      // offline census); b12/b13 are free for Luma.
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // Manual paper white sliders, not the OS reference level. Core shows the UI one on UI_DRAW_TYPE >= 1.
      use_os_reference_white_level = false;

      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      // Not a saved setting: the game's gamma slider, from its ramp ("GammaRamp")
      default_luma_global_game_settings.GammaRampExponent = 1.f;
      default_luma_global_game_settings.Dithering = 1.f;
      // Light AutoHDR on the Bink pass (Video_0x72C37F0F_0x6955CA90): movies bypass the scene. ME1's pair: at 0.5 the peak is 165 nits.
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.LumaBloomEnable = 1.f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      sr_game_tooltip = "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n";

      // DLSS/FSR/Luma TAA: their depth, the camera motion and the reactive masks from the scene depth, and the scene's end before the UI
      native_shaders_definitions.emplace(CompileTimeStringHash("Witcher Motion Vector Fill CS"), ShaderDefinition("Luma_Witcher_MotionVectorFill", reshade::api::pipeline_subobject_type::compute_shader));
      // SMAA: Core registers its 6 passes ("Luma_SMAA_impl.hlsl"); the predication mask from the scene depth
      native_shaders_definitions.emplace(CompileTimeStringHash("Witcher Depth Edges CS"), ShaderDefinition("Luma_Witcher_DepthEdges", reshade::api::pipeline_subobject_type::compute_shader));
      // Luma MSAA's weighted resolve ("OverrideResolveTextureRegion", "CopyOrResolve"), plain 1 / (1 + max channel) weights: no exposure
      native_shaders_definitions.emplace(CompileTimeStringHash("MSAA Resolve PS"), ShaderDefinition{.file_name = "Luma_MSAAResolve_PS", .type = reshade::api::pipeline_subobject_type::pixel_shader});
      // The HDR display map where the GUI starts ("DrawDisplayMap")
      native_shaders_definitions.emplace(CompileTimeStringHash("Witcher Display Map PS"), ShaderDefinition("Luma_Witcher_DisplayMap", reshade::api::pipeline_subobject_type::pixel_shader));
      // SMAA T2x's own passes ("SMAA_T2X" in "Luma_SMAA_impl.hlsl"). The edge detection and the vertex shaders are 1x's.
      native_shaders_definitions.emplace(CompileTimeStringHash("Witcher SMAA T2x Blending Weight Calculation PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_blending_weight_calculation_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("Witcher SMAA T2x Neighborhood Blending PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_neighborhood_blending_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("Witcher SMAA T2x Resolve PS"),
         ShaderDefinition{.file_name = "Luma_SMAA_impl", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "smaa_resolve_ps", .defines_data = {{"SMAA_T2X", "1"}}});
      // Core's motion vector events: the motion vector target in every blend state, the tracked bindings and the vc4 copies (dgVoodoo
      // maps it or updates it)
      SceneMotionVectors::SetEvents<GetSceneMotionVectors>(true);
      reshade::register_event<reshade::addon_event::clear_depth_stencil_view>(OnClearDepthStencilView);
      GammaRamp::Install();
   }

   // Luma MSAA's weighted resolve reads the samples of dgVoodoo's multisampled back buffer (the canvas), created without a shader
   // resource bind (its fp16 mirror copies the description). The bind flag only: the formats stay as created.
   static bool OnCreateResource(reshade::api::device* device, reshade::api::resource_desc& desc, reshade::api::subresource_data* initial_data, reshade::api::resource_usage initial_state)
   {
      if (desc.type != reshade::api::resource_type::texture_2d || desc.texture.samples <= 1 || (desc.usage & reshade::api::resource_usage::shader_resource) != 0 ||
          (desc.usage & reshade::api::resource_usage::render_target) == 0 || (desc.texture.format != reshade::api::format::r8g8b8a8_typeless && desc.texture.format != reshade::api::format::r8g8b8a8_unorm))
         return false;
      desc.usage |= reshade::api::resource_usage::shader_resource;
      return true;
   }

   static void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::create_resource>(OnCreateResource);
      SceneMotionVectors::SetEvents<GetSceneMotionVectors>(false);
      reshade::unregister_event<reshade::addon_event::clear_depth_stencil_view>(OnClearDepthStencilView);
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new TheWitcherGameDeviceData;
      D3D11_BLEND_DESC rgb_blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      rgb_blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
      native_device->CreateBlendState(&rgb_blend_desc, &GetGameDeviceData(device_data).sr_rgb_blend_state);
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool: the last complete frame's counts
      auto& gd = GetGameDeviceData(device_data);
      SceneMotionVectors::RegisterDevValues(gd.mv, &device_data);
      const auto& scene = gd.last_scene_stats;
      Mcp::RegisterCounters({{"scene.smaa", &scene.smaa}, {"scene.smaa_predication", &scene.smaa_predication}, {"scene.camera", &scene.camera}, {"scene.depth_copied", &scene.depth_copied},
                               {"scene.copies", &scene.scene_copies}, {"ui.clears", &scene.ui_clears}, {"ui.display_maps", &scene.display_maps}, {"ui.hidden_draws", &scene.hidden_ui_draws},
                               {"msaa.resolves", &scene.msaa_resolves}, { "msaa.coverage",
                                  &scene.msaa_coverage }},
         &device_data);
      Mcp::RegisterDevValue({"sr.near_plane", Mcp::DevValueKind::Float, &gd.last_scene_stats.near_plane, &device_data});
      Mcp::RegisterDevValue({"sr.far_plane", Mcp::DevValueKind::Float, &gd.last_scene_stats.far_plane, &device_data});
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
      auto& gd = GetGameDeviceData(device_data);
      const bool is_immediate = native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;

      // UI (see "DrawDisplayMap"): the world, then the display map at the first draw into the canvas after the GUI's depth clear, then
      // only GUI up to the present blit. Replaced shaders too ("is_custom_pass"): the present blit, the HUD medallion, Bink.
      if (is_immediate)
      {
         const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
         // Hide Gameplay UI: the GUI's draws into the canvas (the pause menu and inventory too, the world behind them); videos stay
         const bool hide_draw = hide_ui && !original_shader_hashes.Contains(shader_hashes_Video);
         if (original_shader_hashes.Contains(kPresentBlitHash, reshade::api::shader_stage::pixel))
         {
            // LumaData.CustomData1: the display map already ran (the blit then only copies). "updated_cbuffers" skips Core's own bind.
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData, gd.display_mapped ? 1u : 0u);
            updated_cbuffers = true;
            if (original_draw_dispatch_func)
            {
               ReplayFinalBlit(native_device_context, device_data, *original_draw_dispatch_func);
            }
         }
         else if (!gd.world_drawn && (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex)
         {
            com_ptr<ID3D11DepthStencilView> dsv;
            native_device_context->OMGetRenderTargets(0, nullptr, &dsv);
            gd.world_drawn = dsv && GetViewTextureSize(dsv.get()) == output_size;
         }
         else if (gd.display_map_pending || (hide_draw && gd.display_mapped))
         {
            com_ptr<ID3D11RenderTargetView> rtv;
            native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
            if (rtv && GetViewTextureSize(rtv.get()) == output_size)
            {
               if (gd.display_map_pending)
               {
                  gd.display_map_pending = false;
                  gd.display_mapped = DrawDisplayMap(native_device, native_device_context, cmd_list_data, device_data, rtv.get());
#if DEVELOPMENT
                  gd.scene_stats.display_maps += gd.display_mapped;
#endif
               }
               if (hide_draw && gd.display_mapped)
               {
#if DEVELOPMENT
                  gd.scene_stats.hidden_ui_draws++;
#endif
                  return DrawOrDispatchOverrideType::Skip;
               }
            }
         }
      }

      // DLSS/FSR/Luma TAA: the scene's draws with motion vectors or jitter (Core's "DrawWithMotionVectors"), and the fill and upscaler at
      // its first post pass
      if (gd.scene_active && is_immediate && !gd.mv.scene_done)
      {
         if (original_shader_hashes.Contains(kScenePostHashes))
         {
            if (gd.mv.scene_open)
            {
#if DEVELOPMENT
               gd.mv.stats.ended_by = uint32_t(original_shader_hashes.pixel_shaders[0]);
#endif
               // The canvas copies among the pass's textures (dgVoodoo's StretchRect blits copied the scene into the effect's own
               // textures): same size and format as the scene
               gd.mv_scene_copies.clear();
               com_ptr<ID3D11Texture2D> scene;
               if (gd.mv.scene_color && SUCCEEDED(gd.mv.scene_color->QueryInterface(&scene)))
               {
                  D3D11_TEXTURE2D_DESC scene_desc;
                  scene->GetDesc(&scene_desc);
                  com_ptr<ID3D11ShaderResourceView> srvs[8];
                  native_device_context->PSGetShaderResources(0, UINT(std::size(srvs)), &srvs[0]);
                  for (const auto& srv : srvs)
                  {
                     if (!srv)
                        continue;
                     com_ptr<ID3D11Resource> resource;
                     srv->GetResource(&resource);
                     com_ptr<ID3D11Texture2D> texture;
                     if (resource == gd.mv.scene_color || FAILED(resource->QueryInterface(&texture)))
                        continue;
                     D3D11_TEXTURE2D_DESC desc;
                     texture->GetDesc(&desc);
                     if (desc.Width == scene_desc.Width && desc.Height == scene_desc.Height && desc.Format == scene_desc.Format && desc.ArraySize == 1 && desc.SampleDesc.Count == 1)
                     {
                        gd.mv_scene_copies.push_back(resource);
                     }
                  }
               }
               EndScene(native_device, native_device_context, device_data);
            }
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
            if (gd.mv.active && gd.mv.scene_open)
            {
               const std::function<void()>& draw = *original_draw_dispatch_func;
               TakeFrameCamera(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0], dsv.get());
               const bool motion_vectors = SceneMotionVectors::DrawWithMotionVectors<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, draw, rtvs, dsv.get());
               if (!motion_vectors)
               {
                  SceneMotionVectors::UnbindBlendedTarget(&gd.mv, native_device_context, rtvs, dsv.get());
               }
               const bool jitter = !motion_vectors && SceneMotionVectors::DrawWithJitter<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, draw, rtvs, dsv.get());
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
            else if (gd.mv.scene_open && !gd.mv.scene_rtv && rtvs[0] && dsv)
            {
               // SMAA alone: the scene target is the one drawn with the scene depth (the motion vector draws check theirs)
               com_ptr<ID3D11Resource> depth, color;
               dsv->GetResource(&depth);
               rtvs[0]->GetResource(&color);
               if (depth == gd.mv.depth && GetViewTextureSize(rtvs[0].get()) == uint2{uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)})
               {
                  gd.mv.scene_color = color;
                  gd.mv.scene_rtv = rtvs[0];
               }
            }
         }
      }
      // Every draw without a patched shader: the game's own, if the last patched draw's are still bound
      if (is_immediate)
      {
         PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_vertex_shader);
         PatchedDraws::RestoreGameShader(native_device_context, &gd.mv.bound_pixel_shader);
      }
      // Luma MSAA (4x and up, as Kung Fu Panda: 2x gives a coarser edge than the alpha test): the alpha tested materials (foliage, hair,
      // fences) into the multisampled scene with their alpha to coverage version, the game's shader put back after. Only with depth
      // writes: the translucents (no depth write) may alpha test to skip invisible texels.
      if (g_msaa_resolve_enable && g_msaa_coverage_enable && gd.msaa && is_immediate && !is_custom_pass && original_draw_dispatch_func && *original_draw_dispatch_func &&
          original_shader_hashes.pixel_shaders[0] != UINT64_MAX && gd.mv.bound_states.DepthWritten(native_device_context))
      {
         // The target first: most draws need no shader lookup
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
         if (rtv)
         {
            rtv->GetDesc(&rtv_desc);
         }
         // A multisampled texture's sample count is its "w"
         uint4 rt_size = {};
         if (rtv_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMS || rtv_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY)
         {
            com_ptr<ID3D11Resource> rt;
            rtv->GetResource(&rt);
            DXGI_FORMAT rt_format;
            GetResourceInfo(rt.get(), rt_size, rt_format);
         }
         if (rt_size.w >= 4)
         {
            if (ID3D11PixelShader* const coverage_shader = SceneMotionVectors::GetPatchedShader<MotionVectorGame, ID3D11PixelShader>(&gd.mv, native_device, device_data, uint32_t(original_shader_hashes.pixel_shaders[0]), cmd_list_data.pipeline_state_original_pixel_shader, COVERAGE_PATCH).shader.get())
            {
               com_ptr<ID3D11PixelShader> game_shader;
               native_device_context->PSGetShader(&game_shader, nullptr, nullptr);
               native_device_context->PSSetShader(coverage_shader, nullptr, 0);
               (*original_draw_dispatch_func)();
               native_device_context->PSSetShader(game_shader.get(), nullptr, 0);
#if DEVELOPMENT
               gd.scene_stats.msaa_coverage++;
#endif
               return DrawOrDispatchOverrideType::Replaced;
            }
         }
      }
#if ENABLE_BLOOM
      const auto is_pixel_shader = [&](uint32_t hash)
      { return original_shader_hashes.Contains(hash, reshade::api::shader_stage::pixel); };
      // Luma Bloom: the pyramid from the brightpass's fp16 scene copy, after "EndScene" above put the upscaled scene in it. The
      // brightpass's cb4 stays bound for the threshold ("DrawBloom" binds b11 only).
      if (g_luma_bloom_enable && is_immediate && std::ranges::any_of(kGlowBrightpassHashes, is_pixel_shader))
      {
         com_ptr<ID3D11ShaderResourceView> srv_scene;
         native_device_context->PSGetShaderResources(0, 1, &srv_scene);
         gd.srv_luma_bloom.reset(); // "DrawBloom" AddRef's its output into this
         if (srv_scene)
         {
            DrawStateStack<DrawStateStackType::FullGraphics> bloom_state;
            bloom_state.Cache(native_device_context, device_data.uav_max_count);
            // Karis average first, so fireflies die spatially. On the gamma encoded copy, as the vanilla chain blurs.
            com_ptr<ID3D11ShaderResourceView> srv_karis;
            DrawKarisAverage(native_device, native_device_context, device_data, srv_scene.get(), &srv_karis);
            if (srv_karis)
            {
               DrawBloom(native_device, native_device_context, device_data, srv_karis.get(), int(std::size(g_bloom_sigmas)), g_bloom_sigmas, &gd.srv_luma_bloom, 0, kBloomOutputMip);
            }
            bloom_state.Restore(native_device_context);
         }
      }
      // Bound every time, null included (the composite gates on LumaBloomEnable): a stale slot samples garbage
      else if (is_immediate && std::ranges::any_of(kGlowCompositeHashes, is_pixel_shader))
      {
         ID3D11ShaderResourceView* const srv_bloom = gd.srv_luma_bloom.get();
         native_device_context->PSSetShaderResources(kLumaBloomSlot, 1, &srv_bloom);
      }
#endif
      return DrawOrDispatchOverrideType::None;
   }

   // Luma MSAA: dgVoodoo's resolves of the multisampled fp16 canvas (StretchRect into the post passes' textures, Core's indirect
   // upgrades hand their mirrors here) with Core's weighted resolve, on the samples as they are (gamma encoded, 1 = paper white: no
   // exposure), as Kung Fu Panda's. Alpha (values above 1 the post passes read) keeps the hardware resolve's average. A pair it can't
   // bind keeps the hardware resolve.
   bool OverrideResolveTextureRegion(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, uint64_t dst_resource, uint64_t src_resource, DXGI_FORMAT format) override
   {
      if (!g_msaa_resolve_enable || format != DXGI_FORMAT_R16G16B16A16_FLOAT || native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
         return false;
      // Held through the draw so a shader reload can't release them mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const bool resolved = DrawMSAAResolve(native_device, native_device_context, device_data, reinterpret_cast<ID3D11Resource*>(src_resource), reinterpret_cast<ID3D11Resource*>(dst_resource), format);
#if DEVELOPMENT
      GetGameDeviceData(device_data).scene_stats.msaa_resolves += resolved;
#endif
      return resolved;
   }

   // Core's "force_borderless" acts only when the game asks for exclusive fullscreen; the game's windowed mode (registry
   // "FullScreen" 0) keeps its title bar, so the borders go at every swapchain too
   void OnInitSwapchain(reshade::api::swapchain* swapchain) override
   {
      if (game_window)
      {
         CenterWindowAndRemoveBorders();
      }
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      // The game's device exists by its first present, which runs on its render thread
      static bool d3d9_state_filter_tried = false;
      if (!std::exchange(d3d9_state_filter_tried, true))
      {
         IDirect3DDevice9* const d3d9_device = GetGameD3D9Device();
         if (!d3d9_device || !D3D9StateFilter::Install(d3d9_device))
         {
            reshade::log::message(reshade::log::level::warning, "[Witcher] D3D9 state filter off: the game's D3D9 device wasn't found (another witcher.exe build?) or hooking it failed");
         }
      }
      D3D9StateFilter::EndFrame();

      if (const float exponent = GammaRamp::exponent; cb_luma_global_settings.GameSettings.GammaRampExponent != exponent)
      {
         cb_luma_global_settings.GameSettings.GammaRampExponent = exponent;
         device_data.cb_luma_global_settings_dirty = true;
      }

      auto& gd = GetGameDeviceData(device_data);
#if ENABLE_BLOOM
      // Give the memory back on the render thread while off (x86 address space): Karis's output and the pyramid's mips. Kept
      // while on, so the dev MCP can read the last one ("bloom.mip0"); the brightpass redraws it before any glow composite.
      if (!g_luma_bloom_enable)
      {
         gd.srv_luma_bloom.reset();
         ReleaseKarisAverage(device_data);
         device_data.bloom = {};
      }
#endif
      // DLSS/FSR: the history restarts after any frame it didn't draw (menus, loading, just picked); the selection and the motion
      // vector state are fixed here for the next frame (see "IsSRActive")
      gd.sr_active = LatchSRFrame(device_data) && !gd.msaa;
      // SMAA T2x runs on the upscalers' motion vectors and gives way to an upscaler. Turned off, its frames go, and the motion vectors
      // go as when no upscaler is picked.
      gd.t2x_phase = -1;
      const bool t2x_was_active = gd.t2x_active;
      gd.t2x_active = g_smaa_enable && g_smaa_t2x && !gd.sr_active && !gd.msaa;
      if (t2x_was_active && !gd.t2x_active)
      {
         gd.t2x_frames.Release();
         device_data.release_sr_resources = true;
      }
      gd.t2x_frames.ReleaseIfIdle(cb_luma_global_settings.FrameIndex, smaa_idle_release_frames);
      const bool mv_active = IsSRActive(device_data) || gd.t2x_active || (g_mv_enable && !gd.msaa);
      // The uploads the buffer hooks missed while motion vectors were off make every earlier copy stale
      if (!gd.mv.active.exchange(mv_active) && mv_active)
      {
         gd.mv.constants.Restart();
      }
      gd.scene_active = mv_active || g_smaa_enable;
      // SMAA's own resources and the snapshot age apart: RCAS after the upscaler keeps only the snapshot
      if (gd.smaa_idle_frames++ == smaa_idle_release_frames)
      {
         gd.smaa_predication = {};
         ReleaseSMAAIntermediates(device_data);
      }
      if (gd.snapshot_idle_frames++ == smaa_idle_release_frames)
      {
         gd.smaa_input_srv.reset();
         gd.smaa_input_rtv.reset();
         gd.smaa_input.reset();
      }
      // None picked: Core stopped the SR bridge's helper ("ReleaseResources"), our upscaler inputs and output go too. Recreated when
      // an upscaler is picked again (the helper takes seconds to start).
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false))
      {
         gd.sr_output_srv.reset();
         if (!g_mv_enable && !gd.t2x_active)
         {
            const std::unique_lock lock(gd.mv.mutex);
            gd.mv.ReleaseSceneResources();
            // The scene depth's view and copy and the scene copies too (taken again at the next scene), so a resize after None doesn't
            // keep the old ones alive
            gd.mv_depth_copy.reset();
            gd.mv_depth_srv.reset();
            gd.mv_depth_srv_source.reset();
            gd.mv_scene_copies.clear();
         }
      }
      // The pooled vc4 copies only the pool holds are free for the next ones, as many as the last frame asked for; without motion
      // vectors, none
      gd.mv.constants.TrimPool(gd.mv.active);
#if DEVELOPMENT
      gd.mv.stats.constants_pool = uint32_t(gd.mv.constants.pool.size());
#endif
      // The reactive masks go once the fill stopped writing them (DLSS, the masks off, SMAA), like SMAA's resources
      if (gd.mv.reactive_target && cb_luma_global_settings.FrameIndex - gd.mv.sr_reactive_frame > smaa_idle_release_frames)
      {
         const std::unique_lock lock(gd.mv.mutex);
         gd.mv.ReleaseReactiveMasks();
      }
      // A scene no post pass ended ends here: its jitter must not reach the next frame's draws before its first mesh
      gd.mv.scene_open = false;
      gd.mv.scene_done = false;
      gd.mv.frame_ended = true;
      gd.mv.fill_pending = false;
      gd.world_drawn = false;
      gd.display_map_pending = false;
      gd.display_mapped = false;
      // -1 at native resolution, 0 with XeSS (Core biases the anisotropic samplers)
      SetTextureMipLodBias(nullptr, device_data, (IsSRActive(device_data) ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
#if DEVELOPMENT
      gd.mv.last_stats = std::exchange(gd.mv.stats, {});
      gd.last_scene_stats = std::exchange(gd.scene_stats, {});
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
      reshade::get_config_value(nullptr, NAME, "MSAAResolveEnable", g_msaa_resolve_enable);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "Exposure", cb_luma_global_settings.GameSettings.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", cb_luma_global_settings.GameSettings.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", cb_luma_global_settings.GameSettings.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", cb_luma_global_settings.GameSettings.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "Dithering", cb_luma_global_settings.GameSettings.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", cb_luma_global_settings.GameSettings.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", cb_luma_global_settings.GameSettings.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", cb_luma_global_settings.GameSettings.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "LumaBloomEnable", g_luma_bloom_enable);
      cb_luma_global_settings.GameSettings.LumaBloomEnable = g_luma_bloom_enable ? 1.f : 0.f; // Mirrored for the shaders
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      ImGui::SeparatorText("Anti-Aliasing");
      const auto& gd = GetGameDeviceData(device_data);
      if (gd.msaa)
      {
         ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "MSAA is on: DLAA, FSR, XeSS, Luma TAA and SMAA T2x need Anti-aliasing off in the game's options.");
      }
      // The weighted resolve and alpha to coverage: both act only with the game's MSAA on (Saints Row's merged toggle)
      ImGui::BeginDisabled(!gd.msaa);
      DrawSettingCheckbox("Luma MSAA Enable", "MSAAResolveEnable", &g_msaa_resolve_enable, true, "Replaces the game's MSAA with an HDR-aware one (smoother edges on bright lights, foliage and fences; requires Anti-aliasing enabled in the game's options; not used with DLSS/FSR/XeSS or Luma TAA).", !gd.msaa);
      ImGui::EndDisabled();
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: shown off, the saved choice is kept. Not with MSAA
      // ("sr_active"): SMAA runs then.
      const bool sr_active = IsSRActive(device_data);
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Adds SMAA anti-aliasing on top of the game's own MSAA (or alone with it off; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      // T2x needs the motion vectors, which a multisampled scene doesn't get
      const bool t2x_unavailable = sr_active || gd.msaa;
      ImGui::BeginDisabled(!g_smaa_enable || t2x_unavailable);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS, Luma TAA or the game's MSAA (Anti-aliasing in the game's options).", t2x_unavailable);
      ImGui::EndDisabled();
      ImGui::EndDisabled();
      // RCAS sharpens what SMAA (T2x) or the upscaler drew, nothing otherwise
      if (g_smaa_enable || sr_active)
      {
         DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      }
#if DEVELOPMENT
      if (g_smaa_enable && !sr_active)
      {
         // Not a preference: on geometry it relaxes the threshold back to base ULTRA, never below. A bisect switch.
         ImGui::Checkbox("SMAA Predication", &g_smaa_predication);
         if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Finds edges by geometry (scene depth) instead of by brightness alone.\nKeeps textures sharp while still antialiasing real silhouettes.");
         ImGui::SliderFloat("SMAA Predication Tolerance", &g_smaa_pred_tolerance, 0.002f, 0.2f, "%.3f", ImGuiSliderFlags_Logarithmic);
         if (ImGui::IsItemHovered())
            ImGui::SetTooltip("How far a surface may deviate from its local plane before it counts as an edge,\nas a fraction of view depth. Lower = more edges.");
         ImGui::Checkbox("SMAA Predication Debug View", &g_smaa_pred_debug);
         if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Show the predication mask (red) instead of the scene.\nWant: black on flat surfaces, red across silhouettes.");
      }
#endif

      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;
      // Read in "Includes/DisplayMap.hlsl"
      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f,
         "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");

      // Read in "Glow_0x54F4B86D_0xCFC5BB0A.ps_5_0.hlsl"
      ImGui::SeparatorText("Bloom");
      if (DrawSettingCheckbox("Luma Bloom Enable", "LumaBloomEnable", &g_luma_bloom_enable, true, "Replaces the game's bloom with a higher resolution one (the same look, without its blocky, flickering glow)."))
      {
         gs.LumaBloomEnable = g_luma_bloom_enable ? 1.f : 0.f;
      }
      ImGui::BeginDisabled(!g_luma_bloom_enable);
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &gs.BloomIntensity, gs_def.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");
      ImGui::EndDisabled();

      ImGui::SeparatorText("Effects");
      // Read in "Video_0x72C37F0F_0x6955CA90.ps_5_0.hlsl". Inert in SDR: peak == paper white makes PumboAutoHDR an identity.
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &gs.VideoAutoHDREnable, gs_def.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");

      ImGui::BeginDisabled(gs.VideoAutoHDREnable <= 0.5f);
      DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &gs.VideoAutoHDRBoost, gs_def.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      ImGui::EndDisabled();

      DrawSettingCheckbox("Dithering", "Dithering", &gs.Dithering, gs_def.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      ImGui::Checkbox("Hide Gameplay UI", &hide_ui);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }
   }

#if DEVELOPMENT
   void DrawImGuiDevSettings(DeviceData& device_data) override
   {
      ImGui::SeparatorText("Motion Vectors");
      ImGui::Checkbox("MV Enable (without an upscaler)", &g_mv_enable);
      ImGui::Checkbox("MV Force Jitter", &g_mv_force_jitter);
      ImGui::Checkbox("FSR Reactive Mask", &g_sr_reactive_enable);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("Marks the pixels alpha blended draws drew, so FSR, Luma TAA and XeSS trust their history less: the additive ones (glows,\nsparks) as reactive, the others (smoke, glass, water) as reactive over the threshold and as transparency & composition (FSR only). Not saved.");
      ImGui::SliderFloat("FSR Reactive Scale", &g_sr_reactive_scale, 0.f, 4.f);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("The additive draws' reactivity, scaled, capped at 0.9.");
      ImGui::SliderFloat("FSR Reactive Threshold", &g_sr_reactive_threshold, 0.f, 1.f);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("The non-additive draws' alpha under it is 0, over it 0.9 (AMD's binary mask; AMD 0.2).");
      DrawMVDebugViewCombo(&g_mv_debug_view, {"Reactive Mask", "T&C Mask"});
      ImGui::Checkbox("D3D9 State Filter", &D3D9StateFilter::enabled);
      if (ImGui::IsItemHovered())
         ImGui::SetTooltip("Drops redundant D3D9 state calls before dgVoodoo. Not saved.");
      ImGui::Text("D3D9 state calls last frame: forwarded %u, dropped %u", std::accumulate(D3D9StateFilter::last_forwarded.begin(), D3D9StateFilter::last_forwarded.end(), 0u),
         std::accumulate(D3D9StateFilter::last_dropped.begin(), D3D9StateFilter::last_dropped.end(), 0u));
      const auto& gd = GetGameDeviceData(device_data);
      const auto& stats = gd.mv.last_stats;
      const auto& scene = gd.last_scene_stats;
      ImGui::Text("MV draws %u (matched %u, camera only %u, other camera %u, uncopied %u), jitter draws %u, reactive draws %u", stats.motion_vector_draws, stats.matched, stats.camera_only, stats.other_camera, stats.uncopied, stats.jitter_draws, stats.reactive_draws);
      ImGui::Text("Ended by 0x%08X, camera %u, scene copies %u, depth copied %u, upscaler draws %u, SMAA %u (predication %u)", stats.ended_by, scene.camera, scene.scene_copies, scene.depth_copied, stats.sr_draws, scene.smaa, scene.smaa_predication);
   }
#endif

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"The Witcher Enhanced Edition\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, HDR bloom, DLAA, FSR 3/4, XeSS or Luma TAA, SMAA anti-aliasing (with T2x), an HDR-aware MSAA with alpha to coverage and frame generation (FSR or DLSS).\n"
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
      const char* cleared_project_name = ((project_name[0] == '_') ? (project_name + 1) : project_name);
      uint32_t mod_version = 1;
      Globals::SetGlobals(cleared_project_name, "The Witcher Luma mod", "", mod_version);
      // Unreleased: HDR and the gamma slider still need their in-game validation
      Globals::DEVELOPMENT_STATE = Globals::ModDevelopmentState::WorkInProgress;

      // The scheme of Mass Effect 2007 and TW2 under the same wrapper (DEV panel buttons turn each off again).
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;

      // Exclusive fullscreen -> borderless, also when leaving it (alt-tab cannot restore a title bar), as ME1/TW2
      prevent_fullscreen_state = true;
      force_borderless = true;

      // "GammaRamp" swallows the game's desktop gamma ramps; the button resets one the hook missed.
      allow_disabling_gamma_ramp = true;

      // Indirect (creation-time mirrors, substituted at bind): changing dgVoodoo's own creation formats breaks its bookkeeping (TW2).
      // The motion vector draws need the canvas mirror (fp16).
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      enable_indirect_texture_format_upgrades = true;
      enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectDependencies;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_typeless, // dgVoodoo's D3D9 backbuffer surface (the canvas) and the post effects' 4K copies
      };
      // "No1Px": dgVoodoo fills unused SRV slots with 1x1 placeholders, which pass the aspect filter.
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;

      shader_defines_data.append_range(std::vector<ShaderDefineData>{
         {"TONEMAP_TYPE", '1', true, false, "0 - SDR: Vanilla (clipped reference)\n1 - HDR: C-infinity display map + MacLeod-Boynton hue emulation; SDR: rolloff to white from 0.8", 1},
      });
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      game = new TheWitcherGame();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      TheWitcherGame::UnregisterEvents();
      MinHook::Detach(&GammaRamp::hooked);
      D3D9StateFilter::Uninstall();
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   // Once per dll load, after Core's events ("OnInit" can run twice in one load)
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      reshade::register_event<reshade::addon_event::create_resource>(TheWitcherGame::OnCreateResource);
   }

   return TRUE;
}
