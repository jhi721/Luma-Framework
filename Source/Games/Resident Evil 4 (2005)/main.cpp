#define GAME_RESIDENT_EVIL_4_2005 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 1
// Outside DEVELOPMENT only this define makes "original_draw_dispatch_func" non-null (the bloom add is drawn, then antialiased; the
// scene's draws run again with the motion vector shaders)
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// Core's "SceneMotionVectors" reads the shaders from the patch context
#define LUMA_PATCH_BYTECODE_SYNC 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
// A "Super Resolution" choice next to the SR bridge's DLSS, FSR and XeSS, drawn in process on any GPU
#define ENABLE_LUMA_TAA 1
// SMAA on the frame after the bloom add, before the HUD (MGR:R's): the game's only AA is MSAA
#define ENABLE_SMAA 1
// SMAA's area texture without the U-shape smoothing (see "SMAA_AreaTex_SharpU.h")
#define SMAA_SMOOTH_U_SHAPES 0
// RCAS sharpening after SMAA, opt-in (MGR:R's)
#define ENABLE_RCAS 1

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\patched_draws.h" // "PatchedDraws::WriteDynamicConstants"
#include "MotionVectorPatches.h"

// Resident Evil 4 (2005, Ultimate HD Edition) is x86 D3D9: it runs through dgVoodoo (D3D9 -> D3D11), so every hash is a dgVoodoo
// translation (2.87.6 emits ps_5_0, the Linux zip's 2.81.3 ps_4_0).
// HDR: the game has no tonemap and draws straight into its RGBA8 back buffer, which gets an fp16 mirror. The HUD draws into it before
// the frame blend and the color filter, so the whole frame is display mapped last, in dgVoodoo's present blit
// ("Present_0x880A17D3_0x97C61073.ps_4_0.hlsl").

// The full screen passes with one translation per alpha test state: their first draw mirrors the back buffer to fp16. The materials
// can't key it: their translations vary with more of the draw state. Three hashes per pass and dgVoodoo build, 2.87.6 then 2.81.3.
// The replaced passes' and the UI quads' are in their own lists below.
constexpr uint32_t back_buffer_writer_pixel_shaders[] = {
   0x695F2840,
   0x629CA33A,
   0x6B413C5D,
   0x59213CE8,
   0x424EA67D,
   0xBEA51796, // Copy quad (blob 303818a373f3)
   0x3155EF33,
   0xC73F9A54,
   0xB6C6AA2E,
   0x8E72C7B4,
   0xCB9B44FF,
   0xD97388AF, // Screen filters (c90aa7ac934a)
   0x3F3959D6,
   0x6FB85F07, // Sofdec movie (compiled at runtime: 2.87.6 then 2.81.3, both seen live)
};

// The replaced passes, every alpha test translation of both dgVoodoo builds (none, GREATER, GREATEREQUAL; 2.87.6 then 2.81.3), each
// in one file that selects the variant by hash. The bloom add (b14881a104df) is the last pass on the frame before the HUD.
const ShaderHashesList shader_hashes_BloomAdd = {.pixel_shaders = {0x06C3921A, 0x9B30A652, 0x7236EF31, 0xA75FACFC, 0xEAF69DFA, 0x7EE1B817}};
const ShaderHashesList shader_hashes_FrameBlend = {.pixel_shaders = {0x0245FD99, 0x5B7AFDBB, 0x264ECFA4, 0x6C126C46, 0x7DABE7AF, 0x0BCF34A7}};  // 7c95a37f67e2
const ShaderHashesList shader_hashes_ColorFilter = {.pixel_shaders = {0x57FA68EB, 0x27E497B0, 0x39CFAFBE, 0x17C1643E, 0x03356638, 0xE06AA312}}; // 8287f687d5b0
// After the scene and the screen filters the game copies the scene target into a separate "scene copy" (CopyResource), which the bloom
// chain reads: its log pass (2704ce212f06), its bright pass (3847c84d1af5, t0) and the bloom add (t0, which redraws the whole scene
// target). The first of them ends the scene, and each one may publish the upscaled scene into the copy ("PublishUpscaledScene"). Every
// alpha test translation of both dgVoodoo builds: the log pass', the bright pass', then the bloom add's ("shader_hashes_BloomAdd").
const ShaderHashesList shader_hashes_SceneEnd = {.pixel_shaders = {0xE4B7AB34, 0x515BE71E, 0x27872D45, 0x03CDAD22, 0x410510A5, 0x4F2A28E6, 0x1834E8BF, 0x665F9BF6, 0x1763FA0E, 0x019EC080, 0xD8B165A1,
                                                    0xA7257F81, 0x06C3921A, 0x9B30A652, 0x7236EF31, 0xA75FACFC, 0xEAF69DFA, 0x7EE1B817}};
// The UI's quads, every alpha test translation of both dgVoodoo builds: texture * color (54001f83e74f; the HUD, menus and text) and
// vertex color (4e4866412cb6; part of the HUD, and a full screen quad after the frame's copy)
const ShaderHashesList shader_hashes_UITexture = {.pixel_shaders = {0x29987226, 0x4FC7DDC3, 0x727E8856, 0x54B5CBC3, 0x4953679D, 0x7A3015A2}};
const ShaderHashesList shader_hashes_UIColor = {.pixel_shaders = {0x0AF5AAD0, 0x9BF3EB98, 0xBE302C8A, 0xB4B659A5, 0x186E2C72, 0xD7556B51}};
// The frame's copy quads (303818a373f3), drawn last before the brightness option's black quad
const ShaderHashesList shader_hashes_FrameCopy = {.pixel_shaders = {0x695F2840, 0x629CA33A, 0x6B413C5D, 0x59213CE8, 0x424EA67D, 0xBEA51796}};

static bool g_smaa_enable = true;
static bool g_hide_ui = false;       // Session-only, never persisted: a stuck "on" would look like a broken HUD
static float g_rcas_sharpness = 0.f; // RCAS on the antialiased frame, 0 = off
#if DEVELOPMENT
static bool g_skip_brightness_quad = true; // Off: the game's brightness option darkens the frame (an A/B)
#else
constexpr bool g_skip_brightness_quad = true;
#endif
// "Luma MSAA Enable": Core's "DrawMSAAResolve()" in linear light on the fp16 mirrors, with the game's MSAA on (MGR:R's hook)
static bool g_msaa_resolve_enable = true;
#if DEVELOPMENT
static bool g_smaa_predication = true;      // Off: plain SMAA ULTRA (the fallback without a readable scene depth)
static float g_smaa_pred_tolerance = 0.02f; // A fraction of view depth (TW2/Bayonetta's value)
static bool g_smaa_pred_debug = false;      // The predication mask instead of the scene
#else
constexpr bool g_smaa_predication = true;
constexpr float g_smaa_pred_tolerance = 0.02f;
#endif
#if DEVELOPMENT
static bool g_mv_enable = false;     // Motion vectors without an upscaler
static bool g_mv_debug_view = false; // Core's debug draw of the motion vector target
static bool g_sr_reactive_enable = true;
static float g_sr_reactive_scale = 1.f;      // The alpha blended draws' reactivity, scaled (AMD's default 1)
static float g_sr_reactive_threshold = 0.5f; // Under it 0, over it 0.9 (Dead Space's); 0: the scaled reactivity, capped at 0.9
static bool g_sr_reactive_debug_view = false;
// The cached bindings against the bound ones ("mv.bound_state_mismatches"), and the cached targets and patched shaders themselves
// ("PatchedDraws::BoundStates::shadow_targets_and_shaders", off: an A/B of their CPU cost)
static bool g_bound_state_check = false;
static bool g_bound_state_shadow = true;
// The previous vertices' copies into the stream issued together at the scene end ("SceneMotionVectors::State::vertex_copy_batch")
static bool g_vertex_copy_batch = true;
// Off: the CPU skinned models' motion vectors are their root's only (an A/B of the previous vertices)
static bool g_mv_previous_vertices = true;
#else
constexpr bool g_mv_enable = false;
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 1.f;
constexpr float g_sr_reactive_threshold = 0.5f;
#endif
// The reactive masks and SMAA's resources go after this many frames without a write (MEM-11)
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;

using SceneMotionVectors::PixelShaderPatch;

// The frame camera's sources in "bio4.exe" 1.1.0 (TimeDateStamp 0x5a6192e5), static VAs at the image base. The exe is DYNAMIC_BASE: each
// is read at the module's base + (VA - EXE_IMAGE_BASE), and only while the replay side GXSetProjection has its code (re4_tweaks or
// another build may differ). Evidence: a live Frida trace of the GX product builder 0x9327e0 (2026-12-07).
constexpr uintptr_t EXE_IMAGE_BASE = 0x400000;
constexpr uintptr_t EXE_SET_PROJECTION = 0x932bd0; // Replay GXSetProjection, writes the three below
constexpr uint8_t EXE_SET_PROJECTION_CODE[] = {0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x0C, 0x85, 0xC0, 0x75, 0x7C};
constexpr uintptr_t EXE_PROJECTION_TYPE = 0x10c7270; // uint32: 0 perspective, 1 orthographic
constexpr uintptr_t EXE_PROJECTION = 0x10edaa0;      // D3D row vector 4x4 (depth 0..1)
constexpr uintptr_t EXE_ASPECT = 0x10ed730;          // 4x4 after the projection: diag(1, 4/3, 1, 1) in the 16:9 scene, identity in 2D
// CAMERA* (game thread); its view "v_mat" (GameCube 3x4, column vectors) at +0xa4
constexpr uintptr_t EXE_CAMERA = 0xc06f3c;
constexpr uintptr_t EXE_CAMERA_VIEW_OFFSET = 0xa4;
// The game thread records a frame's GX calls into a command buffer the replay thread draws a frame later (two buffers, swapped), so the
// camera above is a frame ahead of the draws while it moves (live 2026-12-07, turning: the draws' view was the one two writes back,
// never the current). GXSetProjection(matrix, type), cdecl, appends a 0x4c byte command {handler, uint16 size, 2 unused bytes (the
// replay loop reads the size as a word), matrix, type}; its handler(command), cdecl, replays it.
constexpr uintptr_t EXE_RECORD_SET_PROJECTION = 0x957660;
constexpr uintptr_t EXE_SET_PROJECTION_COMMAND = 0x953fc0;
// The buffer recorded into: 0x300000 bytes of commands, then uint32s: the replay's read offset, the write offset, the command count
constexpr uintptr_t EXE_COMMAND_BUFFER = 0x11d1a3c;
constexpr uint32_t EXE_COMMAND_BUFFER_SIZE = 0x300000;
constexpr uint32_t EXE_COMMAND_BUFFER_WRITE_OFFSET = 0x300004;
constexpr uint32_t EXE_SET_PROJECTION_COMMAND_SIZE = 0x4c;
constexpr uint32_t EXE_COMMAND_UNUSED_OFFSET = 6;
constexpr uint32_t EXE_SET_PROJECTION_COMMAND_TYPE_OFFSET = 0x48;

// A row vector matrix whose clip w depends on the position (a perspective). An orthographic one (the HUD's, the screen passes') keeps w's
// column exactly (0, 0, 0, 1) through any affine world view, whatever the world's scale.
static bool IsProjecting(const float* m)
{
   return m[3] != 0.f || m[7] != 0.f || m[11] != 0.f;
}

struct ResidentEvil4GameDeviceData final : public GameDeviceData
{
   // The bloom add's output, which SMAA and RCAS read while they write its target
   ComPtr<ID3D11Texture2D> scene_texture;
   ComPtr<ID3D11ShaderResourceView> scene_srv;
   com_ptr<ID3D11Buffer> smaa_metrics_buffer;
   uint32_t smaa_frame = 0; // The last frame SMAA ran, for "IDLE_RELEASE_FRAMES"
   // The scene depth (R24G8, multisampled with the game's MSAA on), which stays bound as the bloom add's depth target
   ComPtr<ID3D11Texture2D> scene_depth;
   ComPtr<ID3D11ShaderResourceView> scene_depth_srv;
   ComPtr<ID3D11Texture2D> smaa_predication;
   ComPtr<ID3D11UnorderedAccessView> smaa_predication_uav;
   ComPtr<ID3D11ShaderResourceView> smaa_predication_srv;
   com_ptr<ID3D11Buffer> smaa_predication_buffer;
#if DEVELOPMENT
   // Totals since the device was created, for the MCP
   uint32_t smaa_runs = 0;
   uint32_t smaa_predicated_runs = 0;
   uint32_t msaa_resolves = 0; // Resolves drawn by "DrawMSAAResolve()"
   uint32_t color_filter_analyses = 0;
#endif
   // The game's MSAA is on (a mirror resolved): "msaa_resolved" this frame, "msaa_active" the last one, for the settings
   bool msaa_resolved = false;
   bool msaa_active = false;
   // The bloom add drew this frame and only the UI's quads since: the HUD's run, whose vertex color quads Hide UI cancels too
   bool hud_phase = false;
   // The last draw was one of the frame's copy quads
   bool after_frame_copy = false;
   // The color filter gradient's readback: one copy in flight at most, mapped without waiting
   ComPtr<ID3D11Texture2D> color_filter_staging;
   bool color_filter_copy_pending = false;
   // What the color filter's replacement reads; no continuation until a gradient is analyzed
   CB::LumaGameData color_filter_continuation = {.ColorFilterPivot = FLT_MAX};

   // ---- Motion vectors and jitter from patched shaders (Core's "SceneMotionVectors"; dgVoodoo's vc4 is the per-draw buffer) ----
   // DLSS, FSR and XeSS run in the x64 helper of Core's SR bridge (the game is 32-bit, see "SRBridge.h"), Luma TAA in process.
   // An upscaler is picked, hasn't failed and the game's MSAA is off, latched at present for the whole frame.
   bool sr_active = false;
   // The upscaler's output goes back into the scene without its alpha, drawn from this view of it
   com_ptr<ID3D11BlendState> sr_rgb_blend_state;
   com_ptr<ID3D11ShaderResourceView> sr_output_srv;
   // The upscalers' input: the scene decoded to linear ("Luma_RE4_SRGamma.hlsl"); and the scene's view for it
   TextureViews sr_input;
   com_ptr<ID3D11Resource> sr_scene;
   com_ptr<ID3D11ShaderResourceView> sr_scene_srv;
   // The upscaler wrote the scene this frame, and the scene copy it was published into since ("PublishUpscaledScene"); reset at present
   bool scene_upscaled = false;
   ID3D11Resource* published_scene_copy = nullptr;
   // Motion vectors this frame (an upscaler or the DEV toggle, set at present) and their state machine. The fill reads the scene depth
   // through "scene_depth_srv" (single sample: the scene never opens with the game's MSAA on).
   SceneMotionVectors::State mv;
   // The upscaler drew the last frame: only then the scene jitters (frames it skips would reach the screen jittered)
   bool mv_jitter_allowed = false;
   float sr_vert_fov = 1.0471976f; // FSR's vertical FOV (radians): the last camera's, 60 degrees until one is seen
   // The upscalers' near and far: the last camera's with a usable projection, Core's defaults until one is seen
   float sr_near_plane = SR::SuperResolutionImpl::DrawData{}.near_plane;
   float sr_far_plane = SR::SuperResolutionImpl::DrawData{}.far_plane;

   // The upscaler's input and our view of Core's output ("sr_output_color"), recreated at the next upscale
   void ReleaseSRInputs()
   {
      sr_output_srv.reset();
      sr_input = {};
   }
#if DEVELOPMENT
   // The scene's perspective draws whose matWVP equals the frame camera (world = identity: the stage), this frame's and the last one's.
   // None in a frame means the view read from the exe was not this frame's (the game and replay threads raced).
   uint32_t camera_agreeing_draws = 0;
   uint32_t last_camera_agreeing_draws = 0;
#endif
};

class ResidentEvil4 final : public Game
{
   static ResidentEvil4GameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<ResidentEvil4GameDeviceData*>(device_data.game);
   }

   // Copies (or resolves) the render target into "scene_texture", recreated on a size or format change. False if it couldn't.
   static bool SnapshotScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ResidentEvil4GameDeviceData* game_device_data, ID3D11RenderTargetView* rtv)
   {
      ComPtr<ID3D11Resource> resource;
      rtv->GetResource(resource.put());
      ComPtr<ID3D11Texture2D> target;
      if (FAILED(resource->QueryInterface(target.put())))
         return false;
      D3D11_TEXTURE2D_DESC target_desc;
      target->GetDesc(&target_desc);
      // A typeless target needs the render target's view format
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      rtv->GetDesc(&rtv_desc);
      D3D11_TEXTURE2D_DESC scene_desc = {};
      if (game_device_data->scene_texture)
      {
         game_device_data->scene_texture->GetDesc(&scene_desc);
      }
      if (scene_desc.Width != target_desc.Width || scene_desc.Height != target_desc.Height || scene_desc.Format != rtv_desc.Format)
      {
         game_device_data->scene_srv.reset();
         game_device_data->scene_texture.reset();
         const D3D11_TEXTURE2D_DESC desc = {.Width = target_desc.Width, .Height = target_desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = rtv_desc.Format, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
         if (FAILED(native_device->CreateTexture2D(&desc, nullptr, game_device_data->scene_texture.put())) || FAILED(native_device->CreateShaderResourceView(game_device_data->scene_texture.get(), nullptr, game_device_data->scene_srv.put())))
         {
            game_device_data->scene_srv.reset();
            game_device_data->scene_texture.reset();
            return false;
         }
      }
      if (target_desc.SampleDesc.Count > 1)
      {
         native_device_context->ResolveSubresource(game_device_data->scene_texture.get(), 0, target.get(), 0, rtv_desc.Format);
      }
      else
      {
         native_device_context->CopySubresourceRegion(game_device_data->scene_texture.get(), 0, 0, 0, 0, target.get(), 0, nullptr);
      }
      return true;
   }

   // SMAA ULTRA on the snapshot, written back into its target (all samples alike when multisampled), predicated by the scene depth's
   // edges ("Luma_RE4_DepthEdges.hlsl"). MGR:R's.
   static void DrawSMAAOnScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11RenderTargetView* target_rtv)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!HasSMAAShaders(device_data))
         return;
      const uint2 size = GetViewTextureSize(gd.scene_srv.get());
      gd.smaa_frame = cb_luma_global_settings.FrameIndex;

      // Scale and mask fall back together: 2 with a null mask raises the threshold frame wide
      auto* const predication_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("RE4 Depth Edges CS"));
      // dgVoodoo leaves the scene depth bound with the depth test off
      ComPtr<ID3D11RenderTargetView> bound_rtv;
      ComPtr<ID3D11DepthStencilView> bound_dsv;
      native_device_context->OMGetRenderTargets(1, bound_rtv.put(), bound_dsv.put());
      ComPtr<ID3D11Texture2D> bound_depth;
      if (bound_dsv)
      {
         ComPtr<ID3D11Resource> resource;
         bound_dsv->GetResource(resource.put());
         resource->QueryInterface(bound_depth.put());
      }
      if (bound_depth.get() != gd.scene_depth.get())
      {
         gd.scene_depth_srv.reset();
         gd.scene_depth = std::move(bound_depth);
      }
      D3D11_TEXTURE2D_DESC depth_desc = {};
      if (gd.scene_depth)
      {
         gd.scene_depth->GetDesc(&depth_desc);
      }
      const bool depth_multisampled = depth_desc.SampleDesc.Count > 1;
      bool predication = g_smaa_predication && predication_shader && depth_desc.Format == DXGI_FORMAT_R24G8_TYPELESS && (depth_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0 && depth_desc.Width == size.x && depth_desc.Height == size.y;
      if (predication && !gd.scene_depth_srv)
      {
         const CD3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc((depth_multisampled ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D), DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
         native_device->CreateShaderResourceView(gd.scene_depth.get(), &depth_srv_desc, gd.scene_depth_srv.put());
      }
      predication = predication && gd.scene_depth_srv;
      if (predication && GetViewTextureSize(gd.smaa_predication_srv.get()) != size)
      {
         gd.smaa_predication_srv.reset();
         gd.smaa_predication_uav.reset();
         gd.smaa_predication.reset();
         const CD3D11_TEXTURE2D_DESC predication_desc(DXGI_FORMAT_R16_FLOAT, size.x, size.y, 1, 1, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS);
         if (FAILED(native_device->CreateTexture2D(&predication_desc, nullptr, gd.smaa_predication.put())) || FAILED(native_device->CreateUnorderedAccessView(gd.smaa_predication.get(), nullptr, gd.smaa_predication_uav.put())) ||
             FAILED(native_device->CreateShaderResourceView(gd.smaa_predication.get(), nullptr, gd.smaa_predication_srv.put())))
         {
            gd.smaa_predication_srv.reset();
            gd.smaa_predication_uav.reset();
            gd.smaa_predication.reset();
         }
      }
      const CB::DepthEdgesConstants predication_constants = {.tolerance = g_smaa_pred_tolerance, .multisampled = (depth_multisampled ? 1u : 0u)};
      predication = predication && gd.smaa_predication_srv && PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.smaa_predication_buffer), &predication_constants, sizeof(predication_constants));
      const CB::SmaaMetrics metrics = {
         .rt_metrics = {1.f / float(size.x), 1.f / float(size.y), float(size.x), float(size.y)},
         .predication = {(predication ? 2.f : 1.f), 0.f, 0.f, 0.f},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(gd.smaa_metrics_buffer), &metrics, sizeof(metrics)))
         return;

      if (predication)
      {
         // Unbind the targets: D3D11 nulls the view of a depth that is still bound as the DSV, and the mask reads all 0
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         // t0 the depth with MSAA off, t1 with it on
         ID3D11ShaderResourceView* const srvs[2] = {(depth_multisampled ? nullptr : gd.scene_depth_srv.get()), (depth_multisampled ? gd.scene_depth_srv.get() : nullptr)};
         ID3D11UnorderedAccessView* const uav = gd.smaa_predication_uav.get();
         ID3D11Buffer* const buffer = gd.smaa_predication_buffer.get();
         native_device_context->CSSetShaderResources(0, 2, srvs);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
         native_device_context->CSSetConstantBuffers(0, 1, &buffer);
         native_device_context->CSSetShader(predication_shader, nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         ID3D11ShaderResourceView* const null_srvs[2] = {};
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         native_device_context->CSSetShaderResources(0, 2, null_srvs);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
         ID3D11RenderTargetView* const rtv = bound_rtv.get();
         native_device_context->OMSetRenderTargets(1, &rtv, bound_dsv.get());
      }
#if DEVELOPMENT
      // Calibration aid: predication's effect is the absence of smearing, which the eye misjudges; judge the mask instead (red)
      if (predication && g_smaa_pred_debug)
      {
         auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
         auto* const copy_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("Copy PS"));
         if (copy_vs && copy_ps)
         {
            DrawStateStack<DrawStateStackType::FullGraphics> draw_state_stack;
            draw_state_stack.Cache(native_device_context, device_data.uav_max_count);
            DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, copy_ps, gd.smaa_predication_srv.get(), target_rtv, size.x, size.y, false);
            draw_state_stack.Restore(native_device_context);
            return;
         }
      }
      gd.smaa_runs++;
      gd.smaa_predicated_runs += (predication ? 1 : 0);
#endif

      // Writing the target is safe: the chain samples the snapshot, never the target itself
      DrawSMAA(native_device, native_device_context, device_data, target_rtv, gd.scene_srv.get(), gd.scene_srv.get(), (predication ? gd.smaa_predication_srv.get() : nullptr), gd.smaa_metrics_buffer.get());
   }

   // Where and how steeply the color filter's replacement continues the gradient above its table: the pivot is the gray, in linear
   // light, where the graded gray's BT.709 relative luminance is steepest (the lowest one on a concave table; a convex toe or an S
   // shape, as the HD Project's gradients 2 and 4, has a tangent at 0.18 that runs under the table). "texels" is RGBA8.
   // Mirrors "Grade()" and "GradedGrayLuminance()" of the shader: bilinear, clamped, the rows at v 0.1 (R'), 0.5 (G') and 0.9 (B').
   static CB::LumaGameData AnalyzeColorFilterGradient(const uint8_t* texels, uint32_t row_pitch, uint32_t width, uint32_t height)
   {
      const auto graded_gray_luminance = [&](float gray)
      {
         const float x = std::clamp(std::pow(gray, 1.f / 2.2f) * float(width) - 0.5f, 0.f, float(width - 1));
         const uint32_t x0 = uint32_t(x);
         const uint32_t x1 = (std::min)(x0 + 1, width - 1);
         float graded[3] = {};
         for (const float v : {0.1f, 0.5f, 0.9f})
         {
            const float y = std::clamp(v * float(height) - 0.5f, 0.f, float(height - 1));
            const uint32_t y0 = uint32_t(y);
            const uint32_t y1 = (std::min)(y0 + 1, height - 1);
            for (uint32_t channel = 0; channel < 3; channel++)
            {
               const auto texel = [&](uint32_t texel_x, uint32_t texel_y)
               { return float(texels[size_t(texel_y) * row_pitch + size_t(texel_x) * 4 + channel]) / 255.f; };
               const float row0 = std::lerp(texel(x0, y0), texel(x1, y0), x - float(x0));
               const float row1 = std::lerp(texel(x0, y1), texel(x1, y1), x - float(x0));
               graded[channel] += std::lerp(row0, row1, y - float(y0));
            }
         }
         return 0.2126f * std::pow(graded[0], 2.2f) + 0.7152f * std::pow(graded[1], 2.2f) + 0.0722f * std::pow(graded[2], 2.2f);
      };

      constexpr size_t gray_count = 512;
      std::array<float, gray_count> luminances = {};
      for (size_t i = 0; i < gray_count; i++)
      {
         luminances[i] = graded_gray_luminance(float(i) / float(gray_count - 1));
      }
      // Least squares over +-25 % of the pivot: about 40 texels of the 8 bit table at 0.18, whose steps a two point secant follows
      constexpr float window_ratio = 0.25f;
      float pivot = 0.18f;
      float pivot_slope = -1.f;
      // Up to the last pivot whose window stays inside the table
      for (float candidate = 0.18f; candidate <= 0.8f; candidate += 0.01f)
      {
         const size_t first = size_t(std::ceil(candidate * (1.f - window_ratio) * float(gray_count - 1)));
         const size_t last = size_t(candidate * (1.f + window_ratio) * float(gray_count - 1));
         float gray_mean = 0.f;
         float luminance_mean = 0.f;
         for (size_t i = first; i <= last; i++)
         {
            gray_mean += float(i) / float(gray_count - 1);
            luminance_mean += luminances[i];
         }
         gray_mean /= float(last - first + 1);
         luminance_mean /= float(last - first + 1);
         float covariance = 0.f;
         float variance = 0.f;
         for (size_t i = first; i <= last; i++)
         {
            const float gray_offset = float(i) / float(gray_count - 1) - gray_mean;
            covariance += gray_offset * (luminances[i] - luminance_mean);
            variance += gray_offset * gray_offset;
         }
         const float slope = covariance / variance;
         // 2 % over the best so far: the table's noise must not move the pivot off a concave gradient's first one
         if (slope > pivot_slope * 1.02f)
         {
            pivot = candidate;
            pivot_slope = slope;
         }
      }
      return {.ColorFilterPivot = pivot, .ColorFilterPivotLuminance = graded_gray_luminance(pivot), .ColorFilterSlope = (std::max)(pivot_slope, 0.f)};
   }

   // At the color filter's draw (one per frame): reads the bound gradient (t1) back and analyzes it. Every time, as the game's menu
   // option swaps the texture and nothing tells a new one from the old: the table is 16 KB and the analysis tens of microseconds.
   static void UpdateColorFilterContinuation(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, ResidentEvil4GameDeviceData* game_device_data)
   {
      if (game_device_data->color_filter_copy_pending)
      {
         D3D11_MAPPED_SUBRESOURCE mapped = {};
         if (FAILED(native_device_context->Map(game_device_data->color_filter_staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) || !mapped.pData)
            return; // Still in flight: the next draw tries again
         D3D11_TEXTURE2D_DESC staging_desc;
         game_device_data->color_filter_staging->GetDesc(&staging_desc);
         game_device_data->color_filter_continuation = AnalyzeColorFilterGradient(static_cast<const uint8_t*>(mapped.pData), mapped.RowPitch, staging_desc.Width, staging_desc.Height);
         native_device_context->Unmap(game_device_data->color_filter_staging.get(), 0);
         game_device_data->color_filter_copy_pending = false;
#if DEVELOPMENT
         game_device_data->color_filter_analyses++;
#endif
      }

      ComPtr<ID3D11ShaderResourceView> gradient_srv;
      native_device_context->PSGetShaderResources(1, 1, gradient_srv.put());
      if (!gradient_srv)
         return;
      ComPtr<ID3D11Resource> gradient_resource;
      gradient_srv->GetResource(gradient_resource.put());
      ComPtr<ID3D11Texture2D> gradient;
      if (FAILED(gradient_resource->QueryInterface(gradient.put())))
         return;
      D3D11_TEXTURE2D_DESC gradient_desc;
      gradient->GetDesc(&gradient_desc);
      // The analysis reads RGBA8 (what dgVoodoo makes of the PNG); anything else keeps the last continuation
      if ((gradient_desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && gradient_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM) || gradient_desc.SampleDesc.Count != 1)
         return;
      D3D11_TEXTURE2D_DESC staging_desc = {};
      if (game_device_data->color_filter_staging)
      {
         game_device_data->color_filter_staging->GetDesc(&staging_desc);
      }
      if (staging_desc.Width != gradient_desc.Width || staging_desc.Height != gradient_desc.Height)
      {
         game_device_data->color_filter_staging.reset();
         const D3D11_TEXTURE2D_DESC desc = {.Width = gradient_desc.Width, .Height = gradient_desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ};
         if (FAILED(native_device->CreateTexture2D(&desc, nullptr, game_device_data->color_filter_staging.put())))
            return;
      }
      native_device_context->CopySubresourceRegion(game_device_data->color_filter_staging.get(), 0, 0, 0, 0, gradient.get(), 0, nullptr);
      game_device_data->color_filter_copy_pending = true;
   }

   // The game's motion vector state for Core's buffer and bind events, null before the device data exists
   static SceneMotionVectors::State* GetSceneMotionVectors(reshade::api::device* device)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      return ((device_data && device_data->game) ? &GetGameDeviceData(*device_data).mv : nullptr);
   }

   // The exe's image when its code at "EXE_SET_PROJECTION" is the known build's, else null (logged once): no frame camera, no motion
   // vectors, the mod runs as without them
   static const uint8_t* GetKnownExeImage()
   {
      static const uint8_t* const image = []() -> const uint8_t*
      {
         const auto* const base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
         const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
         // The furthest address read is the command buffer's pointer
         if (nt->OptionalHeader.SizeOfImage >= EXE_COMMAND_BUFFER + sizeof(uint32_t) - EXE_IMAGE_BASE &&
             std::memcmp(base + (EXE_SET_PROJECTION - EXE_IMAGE_BASE), EXE_SET_PROJECTION_CODE, sizeof(EXE_SET_PROJECTION_CODE)) == 0)
            return base;
         reshade::log::message(reshade::log::level::warning, "[RE4] Unknown bio4.exe code (another build, or patched there): no frame camera, motion vectors stay off");
         return nullptr;
      }();
      return image;
   }

   // The view of each perspective GXSetProjection the game thread records, for the replay thread: the record hook tags the command with
   // a sequence (its unused bytes) and keeps the camera's view under it, the replay hook takes that view back when the command runs.
   // Exact, whatever the distance between the threads; a command recorded untagged (before the hooks, or across a buffer flush) holds
   // stale bytes, which the slot's own sequence refuses unless they name one of the last views.
   struct RecordedView
   {
      std::atomic<uint16_t> sequence = 0; // 0: none, or being written
      std::array<float, 12> view = {};
   };
   static inline std::array<RecordedView, 1024> recorded_views;
   static inline uint16_t record_sequence = 0;        // Game thread
   static inline std::array<float, 12> replayed_view; // Replay thread (the draws'): the last perspective command's
   static inline bool replayed_view_valid = false;
   static inline MinHook::HookedFunction<void(__cdecl*)(const float*, uint32_t)> record_set_projection;
   static inline MinHook::HookedFunction<void(__cdecl*)(uint8_t*)> replay_set_projection;

   static void __cdecl OnRecordSetProjection(const float* matrix, uint32_t type)
   {
      const uint8_t* const image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
      uint8_t* const buffer = *reinterpret_cast<uint8_t* const*>(image + (EXE_COMMAND_BUFFER - EXE_IMAGE_BASE));
      const uint32_t offset = *reinterpret_cast<const uint32_t*>(buffer + EXE_COMMAND_BUFFER_WRITE_OFFSET);
      // A full buffer is flushed first and the command lands elsewhere: left untagged
      if (offset + EXE_SET_PROJECTION_COMMAND_SIZE <= EXE_COMMAND_BUFFER_SIZE)
      {
         uint16_t sequence = 0;
         const uint8_t* const camera = *reinterpret_cast<const uint8_t* const*>(image + (EXE_CAMERA - EXE_IMAGE_BASE));
         if (type == 0 && camera)
         {
            record_sequence = (record_sequence == UINT16_MAX ? 1 : record_sequence + 1);
            sequence = record_sequence;
            RecordedView& recorded = recorded_views[sequence % recorded_views.size()];
            recorded.sequence.store(0, std::memory_order_release);
            std::memcpy(recorded.view.data(), camera + EXE_CAMERA_VIEW_OFFSET, sizeof(recorded.view));
            recorded.sequence.store(sequence, std::memory_order_release);
         }
         // Before the command exists: the original writes the handler and the size around these bytes
         std::memcpy(buffer + offset + EXE_COMMAND_UNUSED_OFFSET, &sequence, sizeof(sequence));
      }
      record_set_projection.original(matrix, type);
   }

   static void __cdecl OnReplaySetProjection(uint8_t* command)
   {
      uint32_t type;
      std::memcpy(&type, command + EXE_SET_PROJECTION_COMMAND_TYPE_OFFSET, sizeof(type));
      if (type == 0)
      {
         uint16_t sequence;
         std::memcpy(&sequence, command + EXE_COMMAND_UNUSED_OFFSET, sizeof(sequence));
         const RecordedView& recorded = recorded_views[sequence % recorded_views.size()];
         std::array<float, 12> view;
         const bool before = sequence != 0 && recorded.sequence.load(std::memory_order_acquire) == sequence;
         std::memcpy(view.data(), recorded.view.data(), sizeof(view));
         // Not rewritten meanwhile (the game thread 1024 perspective projections ahead)
         replayed_view_valid = before && recorded.sequence.load(std::memory_order_acquire) == sequence;
         if (replayed_view_valid)
         {
            replayed_view = view;
         }
      }
      replay_set_projection.original(command);
   }

   // The frame camera from the exe, laid out as the "frame_camera" in vc4: transpose(view as 4x4) x projection x aspect, row vectors, as
   // the GX layer's product builder (0x9327e0) makes each draw's matWVP from its model-view. Null on an unknown exe, before the game's
   // camera's view was replayed, or while the current projection isn't a perspective. The view is the one recorded with the last
   // replayed perspective projection ("OnReplaySetProjection"): the game thread's own is a frame ahead.
   static SceneMotionVectors::ConstantsCopy ReadExeFrameCamera()
   {
      const uint8_t* const image = GetKnownExeImage();
      if (!image || *reinterpret_cast<const uint32_t*>(image + (EXE_PROJECTION_TYPE - EXE_IMAGE_BASE)) != 0)
         return nullptr;
      if (!replayed_view_valid)
         return nullptr;
      const auto read_matrix = [image](uintptr_t address)
      {
         Math::Matrix44D matrix;
         std::copy_n(reinterpret_cast<const float*>(image + (address - EXE_IMAGE_BASE)), 16, matrix.GetData());
         return matrix;
      };
      // The GameCube 3x4 (rows of column vectors, translation in the 4th column) as a 4x4, transposed: a row vector view
      const float* const view_3x4 = replayed_view.data();
      Math::Matrix44D view;
      for (int row = 0; row < 4; row++)
      {
         for (int column = 0; column < 4; column++)
         {
            view.GetData()[row * 4 + column] = (column < 3 ? double(view_3x4[column * 4 + row]) : (row == 3 ? 1.0 : 0.0));
         }
      }
      constexpr UINT offset = MotionVectorPatches::frame_camera.row * 16;
      auto constants = std::make_shared<std::vector<uint8_t>>(offset + SceneMotionVectors::CAMERA_SIZE);
      SceneMotionVectors::WriteMatrix(constants.get(), offset, view * read_matrix(EXE_PROJECTION) * read_matrix(EXE_ASPECT));
      if (!IsProjecting(reinterpret_cast<const float*>(constants->data() + offset)))
         return nullptr;
      return constants;
   }

   // The depth and camera motion fill ("Luma_RE4_MotionVectorFill.hlsl"), with the reactive masks if "write_reactive". The caller caches
   // and restores the state. False if it didn't run.
   static bool FillMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_reactive)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const fill_shader = FindShader(device_data.native_compute_shaders, CompileTimeStringHash("RE4 Motion Vector Fill CS"));
      if (!fill_shader || !gd.mv.uav || !gd.mv.device_depth_uav || !gd.mv.camera || !gd.scene_depth_srv)
         return false;
      CB::MotionVectorFillConstants constants = {
         .jitter_ndc = {gd.mv.jitter_ndc[0], gd.mv.jitter_ndc[1]},
         .reactive_scale = g_sr_reactive_scale,
         .reactive_threshold = g_sr_reactive_threshold,
         .reactive_enabled = (write_reactive ? 1.f : 0.f),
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
      static constexpr const char* log_tag = "RE4";
      static constexpr MotionVectorPatch::Layout layout = MotionVectorPatches::layout;
      static constexpr auto cameras = MotionVectorPatches::cameras;
      static constexpr auto tie_break_rows = MotionVectorPatches::tie_break_rows;
      static constexpr auto frame_camera = MotionVectorPatches::frame_camera;
      static constexpr uint32_t previous_vertices_slot = MotionVectorPatches::previous_vertices_slot;
      // The GX port streams every primitive into a dynamic vertex buffer each frame: the scene's non-indexed strips move to another
      // "first_vertex" every frame (live 2026-12-07, PS 0x78BB0CB0: 13 vertices at 453, then 466), so no keyed draw ever matched
      // its previous frame; the matWVP tie-break tells apart the objects sharing shaders and counts
      static constexpr bool streamed_vertices = true;
      static constexpr const char* patch_names[size_t(PixelShaderPatch::COUNT)] = {"MV PS", "MV PS (mask)", "MV PS (mask)", "MV PS (blended)", "MV PS (blended, mask)", "", "", ""};
      // Nearly every material blends SRC_ALPHA / INV_SRC_ALPHA with depth write and gets its own motion vectors, so only the alpha
      // blended draws without a previous frame match (particles: their motion is unknown) and the draws the motion vector path refuses
      // (additive) may write the reactive mask
      static constexpr PixelShaderPatch blended_mask_patch = PixelShaderPatch::GAME_0;

      // The scene: the fp16 mirror of dgVoodoo's RGBA8 back buffer, or the back buffer itself before it is mirrored; single sample, with
      // a shader resource view (the upscaler reads it)
      static bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& rtv_desc, const D3D11_TEXTURE2D_DESC& color_desc)
      {
         const bool format = rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || rtv_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || rtv_desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
         return format && color_desc.SampleDesc.Count == 1 && (color_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
      }

      // The upscalers that read the reactive mask: FSR and Luma TAA (DLSS's current presets ignore it, DLSS-Best-Practices TRN-2)
      static bool ReactiveMaskUsed(const DeviceData& device_data)
      {
         return g_sr_reactive_enable && static_cast<const ResidentEvil4GameDeviceData*>(device_data.game)->sr_active && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
      }

      static bool MaskUnmatchedBlended(DeviceData& device_data)
      {
         return ReactiveMaskUsed(device_data);
      }

      static bool CanFill(DeviceData& device_data)
      {
         return GetGameDeviceData(device_data).scene_depth_srv && HasShaders(device_data.native_compute_shaders, CompileTimeStringHash("RE4 Motion Vector Fill CS"));
      }

      // Nearly every material draw blends (SRC_ALPHA / INV_SRC_ALPHA, the sky first): the texels no draw wrote get their camera motion
      // before the first one blends over the fill's marker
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

   // Opens the scene at the frame's first perspective draw depth tested into output sized, single sample color and depth (the scene's;
   // the dgVoodoo blits and the shadow and screen copies have their own): takes the scene depth and the frame camera from the exe, rolls
   // the last frame's camera and objects over, and jitters the scene for the upscaler. Once per present.
   static void OpenScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, const CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash)
   {
      auto& gd = GetGameDeviceData(device_data);
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(1, &rtv, &dsv);
      if (!rtv || !dsv || !gd.mv.bound_states.DepthTested(native_device_context))
         return;
      ComPtr<ID3D11Resource> depth_resource;
      dsv->GetResource(depth_resource.put());
      ComPtr<ID3D11Texture2D> depth;
      ComPtr<ID3D11Resource> color_resource;
      rtv->GetResource(color_resource.put());
      ComPtr<ID3D11Texture2D> color;
      if (FAILED(depth_resource->QueryInterface(depth.put())) || FAILED(color_resource->QueryInterface(color.put())))
         return;
      D3D11_TEXTURE2D_DESC depth_desc;
      depth->GetDesc(&depth_desc);
      D3D11_TEXTURE2D_DESC color_desc;
      color->GetDesc(&color_desc);
      const uint2 output_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
      if (depth_desc.SampleDesc.Count != 1 || depth_desc.Format != DXGI_FORMAT_R24G8_TYPELESS || depth_desc.Width != output_size.x || depth_desc.Height != output_size.y ||
          color_desc.SampleDesc.Count != 1 || color_desc.Width != output_size.x || color_desc.Height != output_size.y)
         return;
      if (SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, vertex_shader_hash).camera_offset == 0)
         return;
      SceneMotionVectors::ConstantsCopy camera = ReadExeFrameCamera();
      if (!camera)
         return;
      // The fill's view of the scene depth, shared with SMAA's predication (the same resource and dimension: single sample)
      if (depth.get() != gd.scene_depth.get())
      {
         gd.scene_depth_srv.reset();
         gd.scene_depth = std::move(depth);
         const CD3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R24_UNORM_X8_TYPELESS);
         native_device->CreateShaderResourceView(gd.scene_depth.get(), &depth_srv_desc, gd.scene_depth_srv.put());
      }
      // Halton (2, 3) over the upscaler's phase count; pixels to NDC (y up). None until the upscaler is ready (the bridge's helper
      // starting shows the scene as it is).
      const SR::InstanceData* sr_instance_data = (gd.sr_active ? device_data.GetSRInstanceData() : nullptr);
      if (sr_instance_data && !sr_implementations[device_data.sr_type]->IsReady(sr_instance_data))
      {
         sr_instance_data = nullptr;
      }
      const std::array<float, 2> jitter = ((sr_instance_data && gd.mv_jitter_allowed) ? GetSRJitter(device_data, sr_instance_data) : std::array<float, 2>{});
      if (SceneMotionVectors::BeginFrame(&gd.mv, native_device, native_device_context, dsv.get(), output_size, jitter))
      {
         SceneMotionVectors::SetFrameCamera<MotionVectorGame>(&gd.mv, std::move(camera));
      }
   }

   // DLAA, FSR, XeSS or Luma TAA on the jittered scene, its depth (from the fill) and the motion vectors; the result goes back into the
   // scene's color, its alpha kept. False if it didn't draw (missing input, or the upscaler failed). "reactive_mask": the fill wrote
   // this scene's masks. Dead Space Trilogy's, without RCAS (RE4's runs after the bloom add).
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool reactive_mask)
   {
      auto& gd = GetGameDeviceData(device_data);
      auto* const copy_vs = FindShader(device_data.native_vertex_shaders, CompileTimeStringHash("Copy VS"));
      auto* const decode_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("RE4 SR Decode PS"));
      auto* const encode_ps = FindShader(device_data.native_pixel_shaders, CompileTimeStringHash("RE4 SR Encode PS"));
      if (!gd.mv.texture || !gd.mv.camera || !gd.mv.device_depth || !gd.mv.scene_color || !gd.mv.scene_rtv || !gd.sr_rgb_blend_state || !copy_vs || !decode_ps || !encode_ps)
         return false;
      com_ptr<ID3D11Texture2D> scene;
      if (FAILED(gd.mv.scene_color->QueryInterface(&scene)))
         return false;
      D3D11_TEXTURE2D_DESC scene_desc = {};
      scene->GetDesc(&scene_desc);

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
      const bool output_recreated = EnsureSRTextures(native_device, &device_data, uint2{scene_desc.Width, scene_desc.Height}, std::addressof(gd.sr_output_srv), &gd.sr_input);
      if (!device_data.sr_output_color || !gd.sr_output_srv || !gd.sr_input.srv || !gd.sr_input.rtv || !gd.sr_scene_srv)
      {
         device_data.sr_suppressed = true;
         return false;
      }

      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, decode_ps,
         gd.sr_scene_srv.get(), gd.sr_input.rtv.get(), scene_desc.Width, scene_desc.Height, true);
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
            // The fp16 mirror of dgVoodoo's RGBA8 back buffer (1 = paper white, the values above it kept by the upgrade), decoded to linear
            .hdr = true,
            // The motion vectors are UV deltas, previous minus current
            .mvs_x_scale = float(scene_desc.Width),
            .mvs_y_scale = float(scene_desc.Height),
            .auto_exposure = sr.type != SR::Type::FSR,
            .render_preset = dlss_render_preset,
         };
         sr.implementation->UpdateSettings(sr.instance_data, native_device_context, settings_data);
         // FSR requires a FOV (it errors on 0): a camera without an up axis or a usable projection keeps the last ones. The frame camera
         // from the exe (see "ReadExeFrameCamera"), a row vector view projection with a standard depth (near at 0).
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
            .bias_mask = (reactive_mask ? gd.mv.reactive.get() : nullptr),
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
      // Encoded back into the scene. The RGB write mask keeps the scene's alpha (unknown use, not opaque).
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), gd.sr_rgb_blend_state.get(), nullptr, copy_vs, encode_ps,
         gd.sr_output_srv.get(), gd.mv.scene_rtv.get(), scene_desc.Width, scene_desc.Height, true);
      return true;
   }

   // Ends the scene at the first pass that reads the scene copy (see "shader_hashes_SceneEnd"): the fill (the last camera motion, the
   // depth, the reactive masks), then the upscaler into the scene target
   static void EndScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& gd = GetGameDeviceData(device_data);
      gd.mv.scene_open = false;
      gd.mv.scene_done = true;
      SceneMotionVectors::FlushVertexCopies(&gd.mv, native_device_context);
      // The scene rendered this frame, also when no post pass flags it (Core's SR tick reads it)
      device_data.has_drawn_main_post_processing = true;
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
      const bool filled = std::exchange(gd.mv.fill_pending, false) && FillMotionVectors(native_device, native_device_context, device_data, write_reactive);
      // The upscaler's depth comes from the fill
      if (gd.sr_active && filled)
      {
         gd.scene_upscaled = DrawUpscaler(native_device, native_device_context, device_data, write_reactive);
#if DEVELOPMENT
         gd.mv.stats.sr_draws += gd.scene_upscaled;
#endif
      }
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

   // The upscaled scene into the scene copy the bloom chain reads: the game copied the jittered scene into it before the scene ended. At
   // each scene end pass, from its t0 when that is the copy (not the scene itself, single sample, the scene's size and format), once per
   // copy a frame. A t0 of another size (the log pass may read a downscale) is left to a later pass. "bloom_add": the last chance; with
   // nothing published the frame would show the jittered scene, so the upscaler gives way.
   static void PublishUpscaledScene(ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool bloom_add)
   {
      auto& gd = GetGameDeviceData(device_data);
      if (!gd.scene_upscaled || !gd.mv.scene_color)
         return;
      com_ptr<ID3D11ShaderResourceView> srv;
      native_device_context->PSGetShaderResources(0, 1, &srv);
      com_ptr<ID3D11Resource> copy;
      if (srv)
      {
         srv->GetResource(&copy);
      }
      bool qualifies = false;
      com_ptr<ID3D11Texture2D> copy_texture;
      com_ptr<ID3D11Texture2D> scene_texture;
      if (copy && copy != gd.mv.scene_color && SUCCEEDED(copy->QueryInterface(&copy_texture)) && SUCCEEDED(gd.mv.scene_color->QueryInterface(&scene_texture)))
      {
         D3D11_TEXTURE2D_DESC copy_desc;
         copy_texture->GetDesc(&copy_desc);
         D3D11_TEXTURE2D_DESC scene_desc;
         scene_texture->GetDesc(&scene_desc);
         qualifies = copy_desc.SampleDesc.Count == 1 && copy_desc.Width == scene_desc.Width && copy_desc.Height == scene_desc.Height && copy_desc.Format == scene_desc.Format;
      }
      if (qualifies && copy.get() != gd.published_scene_copy)
      {
         native_device_context->CopyResource(copy.get(), gd.mv.scene_color.get());
         gd.published_scene_copy = copy.get();
      }
      else if (bloom_add && !qualifies && !gd.published_scene_copy)
      {
         device_data.sr_suppressed = true;
      }
   }

   // The scene's draws with motion vectors or jitter (see "DrawWithMotionVectors"), from its open ("OpenScene") to its end ("EndScene").
   // The screen passes and the HUD read matWVP too: they're kept out by their orthographic matWVP, never by shader. Then every draw
   // without a patched shader gets the game's own back, if the last patched draw's are still bound. True if the draw was drawn again.
   static bool DrawSceneMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data,
      reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, std::function<void()>* original_draw_dispatch_func)
   {
      auto& gd = GetGameDeviceData(device_data);
      const bool mesh_draw = (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex && original_draw_dispatch_func && *original_draw_dispatch_func;
      if (gd.mv.active && mesh_draw && (gd.mv.scene_open || !gd.mv.scene_done))
      {
         // matWVP as the draw reads it (the bound vc4's last upload), null before the buffer's first upload since it was registered
         const float* world_view_projection = nullptr;
         if (ID3D11Buffer* const buffer = gd.mv.bound_states.ObjectBuffer(native_device_context))
         {
            constexpr size_t offset = MotionVectorPatches::world_view_projection_row * 16;
            if (const std::vector<uint8_t>* const latest = gd.mv.constants.Latest(gd.mv.constants.Register(buffer)); latest && latest->size() >= offset + SceneMotionVectors::CAMERA_SIZE)
            {
               world_view_projection = reinterpret_cast<const float*>(latest->data() + offset);
            }
         }
         const bool perspective = world_view_projection && IsProjecting(world_view_projection);
         if (!gd.mv.scene_open && perspective)
         {
            OpenScene(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]);
         }
         if (gd.mv.scene_open)
         {
            // Without a query on most draws (the AddRef and Release of every bound view cost a millisecond a frame at 4K); a copy, which
            // a refused draw unbinds the motion vector target from
            const PatchedDraws::TargetViews& bound_targets = SceneMotionVectors::BoundTargets(&gd.mv, native_device_context, cmd_list_data);
            ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            std::copy_n(bound_targets.rtvs, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs);
            ID3D11DepthStencilView* const dsv = bound_targets.dsv;
            const bool motion_vectors = perspective && SceneMotionVectors::DrawWithMotionVectors<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes,
                                                          *original_draw_dispatch_func, rtvs, dsv);
            if (!motion_vectors)
            {
               SceneMotionVectors::UnbindBlendedTarget(&gd.mv, native_device_context, rtvs, dsv);
            }
            // The internal dgVoodoo blits read no vc4: the bound one may be a mesh's
            const bool jitter = !motion_vectors && perspective &&
                                SceneMotionVectors::GetPatchedVertexShader<MotionVectorGame>(&gd.mv, native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]).camera_offset != 0 &&
                                SceneMotionVectors::DrawWithJitter<MotionVectorGame>(&gd.mv, native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv);
#if DEVELOPMENT
            if (motion_vectors && gd.mv.camera)
            {
               // Equal to the frame camera within float rounding of the game's product, per row
               const float* const camera = reinterpret_cast<const float*>(gd.mv.camera->data() + MotionVectorPatches::frame_camera.row * 16);
               bool agrees = true;
               for (int row = 0; row < 4; row++)
               {
                  float scale = 0.f;
                  for (int column = 0; column < 4; column++)
                  {
                     scale = (std::max)(scale, std::abs(camera[row * 4 + column]));
                  }
                  for (int column = 0; column < 4; column++)
                  {
                     agrees = agrees && std::abs(world_view_projection[row * 4 + column] - camera[row * 4 + column]) <= 1e-5f * scale;
                  }
               }
               gd.camera_agreeing_draws += (agrees ? 1 : 0);
            }
            Mcp::Annotate(cmd_list_data, motion_vectors ? "mv" : (jitter ? "jitter" : (perspective ? "unpatched" : "screen")));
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
   // Core's motion vector events: the motion vector target in every blend state, the tracked bindings and the vc4 copies
   static void SetEvents(bool enable)
   {
      SceneMotionVectors::SetEvents<GetSceneMotionVectors>(enable);
      if (!enable)
      {
         MinHook::Detach(&record_set_projection);
         MinHook::Detach(&replay_set_projection);
      }
   }

   // The weighted resolve reads the samples of the MSAA targets, which dgVoodoo creates without a shader resource bind (their mirrors
   // copy it). The bind flag only: the formats stay as created.
   static bool OnCreateResource(reshade::api::device* device, reshade::api::resource_desc& desc, reshade::api::subresource_data* initial_data, reshade::api::resource_usage initial_state)
   {
      const bool is_msaa_target = desc.type == reshade::api::resource_type::texture_2d && desc.texture.samples > 1 && (desc.usage & reshade::api::resource_usage::render_target) != 0 &&
                                  (desc.texture.format == reshade::api::format::r8g8b8a8_typeless || desc.texture.format == reshade::api::format::r8g8b8a8_unorm);
      if (!is_msaa_target || (desc.usage & reshade::api::resource_usage::shader_resource) != 0)
         return false;
      desc.usage |= reshade::api::resource_usage::shader_resource;
      return true;
   }

   void OnInit(bool async) override
   {
      // The frame stays gamma encoded (1 = paper white) up to the present blit's display map; the composition encodes scRGB. The HUD is
      // part of the frame (UI_DRAW_TYPE 0): one paper white for both.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1'); // Gamma 2.2 in and out, as the other D3D9 games under the same wrapper
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('0');

      // The manual paper white slider, as the other dgVoodoo mods
      use_os_reference_white_level = false;

      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.Dithering = 1.f;
      // The movies carry nothing above 1: without AutoHDR they sit flat at paper white
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      default_luma_global_game_settings.ColorFilterStrength = 1.f;
      default_luma_global_game_settings.FrameBlending = 1.f;
      default_luma_global_game_settings.GameGammaCRT = 0.f;
      default_luma_global_game_settings.WhitePointD93 = 0.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      // The game's translations bind cb0, cb3 and cb4 only (seen live)
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;
      luma_ui_cbuffer_index = -1;

      // SMAA: Core registers its 6 passes ("Luma_SMAA_impl.hlsl"); the predication mask from the scene depth
      native_shaders_definitions.emplace(CompileTimeStringHash("RE4 Depth Edges CS"), ShaderDefinition("Luma_RE4_DepthEdges", reshade::api::pipeline_subobject_type::compute_shader));
      // The MSAA resolve in linear light: the scene is gamma encoded and stays under 1 nearly everywhere, so the weights alone would only
      // darken its edges. No exposure (1 = paper white).
      native_shaders_definitions.emplace(CompileTimeStringHash("MSAA Resolve PS"), ShaderDefinition{.file_name = "Luma_MSAAResolve_PS", .type = reshade::api::pipeline_subobject_type::pixel_shader, .defines_data = {{"MSAA_RESOLVE_GAMMA", "2.2"}}});
      // The motion vectors' fill: the upscalers' depth and the camera motion from the scene depth
      native_shaders_definitions.emplace(CompileTimeStringHash("RE4 Motion Vector Fill CS"), ShaderDefinition{.file_name = "Luma_RE4_MotionVectorFill", .type = reshade::api::pipeline_subobject_type::compute_shader});
      // The upscalers' input decoded to linear, their output encoded back into the scene
      native_shaders_definitions.emplace(CompileTimeStringHash("RE4 SR Decode PS"),
         ShaderDefinition{.file_name = "Luma_RE4_SRGamma", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "decode_ps"});
      native_shaders_definitions.emplace(CompileTimeStringHash("RE4 SR Encode PS"),
         ShaderDefinition{.file_name = "Luma_RE4_SRGamma", .type = reshade::api::pipeline_subobject_type::pixel_shader, .function_name = "encode_ps"});

      sr_game_tooltip = "Needs Anti-Aliasing off in the game's options. DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n";

#if DEVELOPMENT
      Mcp::RegisterToggles({{"hide_ui", &g_hide_ui}, {"skip_brightness_quad", &g_skip_brightness_quad}, {"msaa_resolve_enable", &g_msaa_resolve_enable}, {"smaa_enable", &g_smaa_enable}, {"smaa_predication", &g_smaa_predication}, {"smaa_pred_debug", &g_smaa_pred_debug},
         {"mv_enable", &g_mv_enable}, {"bound_state_check", &g_bound_state_check}, {"bound_state_shadow", &g_bound_state_shadow}, {"vertex_copy_batch", &g_vertex_copy_batch}, {"mv_previous_vertices", &g_mv_previous_vertices}, {"mv_debug_view", &g_mv_debug_view}, {"sr_reactive_enable", &g_sr_reactive_enable}, { "sr_reactive_debug_view",
            &g_sr_reactive_debug_view }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"smaa_pred_tolerance", &g_smaa_pred_tolerance, 0.f, 0.2f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f},
         {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("scene.snapshot", scene_srv), MCP_GAME_TEXTURE("smaa.depth", scene_depth_srv), MCP_GAME_TEXTURE("smaa.pred_mask", smaa_predication_srv),
         MCP_GAME_TEXTURE("mv.velocity", mv.texture), MCP_GAME_TEXTURE("mv.depth", mv.device_depth), MCP_GAME_TEXTURE("sr.reactive", mv.reactive),
         MCP_GAME_TEXTURE("sr.transparency", mv.transparency), MCP_GAME_TEXTURE("sr.draws_mask", mv.reactive_target), MCP_GAME_TEXTURE("sr.input", sr_input.srv),
         MCP_GAME_TEXTURE("sr.output", sr_output_srv)});
#endif
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new ResidentEvil4GameDeviceData;
      auto& gd = GetGameDeviceData(device_data);
      // The scene's draws read their targets and replace their shaders without device queries: 13.4k draws a frame
      gd.mv.bound_states.shadow_targets_and_shaders = true;
      // The upscaler's output goes back into the scene without its alpha (unknown use, not opaque)
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
      native_device->CreateBlendState(&blend_desc, &gd.sr_rgb_blend_state);
#if DEVELOPMENT
      Mcp::RegisterCounters({{"color_filter.analyses_total", &gd.color_filter_analyses}, {"msaa.resolves_total", &gd.msaa_resolves}, {"smaa.runs_total", &gd.smaa_runs}, { "smaa.predicated_runs_total",
                                &gd.smaa_predicated_runs }},
         &device_data);
      // The last complete frame's counts ("mv.*"), the patched shader caches ("luma_mv_patches")
      SceneMotionVectors::RegisterDevValues(gd.mv, &device_data);
      Mcp::RegisterCounter("mv.camera_agreeing_draws", &gd.last_camera_agreeing_draws, &device_data);
#endif
   }

   void OnDestroyDeviceData(DeviceData& device_data) override
   {
#if DEVELOPMENT
      Mcp::Unregister(&device_data);
#endif
      Game::OnDestroyDeviceData(device_data);
   }

   // Core's "force_borderless" acts only when the game asks for exclusive fullscreen; the game's windowed mode (config.ini
   // "fullscreen 0") keeps its title bar, so the borders go at every swapchain too (The Witcher's)
   void OnInitSwapchain(reshade::api::swapchain* swapchain) override
   {
      if (game_window)
      {
         CenterWindowAndRemoveBorders();
      }
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      if (!cmd_list_data.is_primary)
         return DrawOrDispatchOverrideType::None;
      auto& game_device_data = GetGameDeviceData(device_data);
      if (DrawSceneMotionVectors(native_device, native_device_context, cmd_list_data, device_data, stages, original_shader_hashes, original_draw_dispatch_func))
         return DrawOrDispatchOverrideType::Replaced;
      if (!original_shader_hashes.Contains(shader_hashes_SceneEnd))
      {
         if (original_shader_hashes.pixel_shaders[0] == SHADER_HASH_NONE)
            return DrawOrDispatchOverrideType::None;
         if (original_shader_hashes.Contains(shader_hashes_ColorFilter))
         {
            UpdateColorFilterContinuation(native_device, native_device_context, &game_device_data);
         }
         // The brightness option: a full screen black vertex color quad right after the frame's copy quads, alpha 0.6 at the lowest
         // brightness and 1/255 at the highest (live 2026-12-08). Skipped, as at the highest: the PC port's darkening has no GameCube
         // counterpart to keep (there the option scaled the VI copy filter, identity at the default).
         const bool after_frame_copy = std::exchange(game_device_data.after_frame_copy, original_shader_hashes.Contains(shader_hashes_FrameCopy));
         if (g_skip_brightness_quad && after_frame_copy && original_shader_hashes.Contains(shader_hashes_UIColor))
            return DrawOrDispatchOverrideType::Replaced;
         // Nothing below acts otherwise: two lookups less on each of the scene's draws
         if (!g_hide_ui && !game_device_data.hud_phase)
            return DrawOrDispatchOverrideType::None;
         const bool is_ui_texture = original_shader_hashes.Contains(shader_hashes_UITexture);
         const bool is_ui_color = original_shader_hashes.Contains(shader_hashes_UIColor);
         game_device_data.hud_phase = game_device_data.hud_phase && (is_ui_texture || is_ui_color);
         // Hide UI: cancel the textured quads anywhere in the frame (the HUD, menus, prompts) and the vertex color ones of the HUD's
         // run; the vertex color quads elsewhere may be screen fades. Only into a target of the output's size: one drawn into an
         // offscreen target may be cached by the game and never drawn again.
         if (!g_hide_ui || !(is_ui_texture || (is_ui_color && game_device_data.hud_phase)))
            return DrawOrDispatchOverrideType::None;
         ComPtr<ID3D11RenderTargetView> ui_rtv;
         native_device_context->OMGetRenderTargets(1, ui_rtv.put(), nullptr);
         if (!ui_rtv)
            return DrawOrDispatchOverrideType::None;
         const uint2 ui_target_size = GetViewTextureSize(ui_rtv.get());
         if (float(ui_target_size.x) != device_data.output_resolution.x || float(ui_target_size.y) != device_data.output_resolution.y)
            return DrawOrDispatchOverrideType::None;
         return DrawOrDispatchOverrideType::Replaced;
      }
      if (game_device_data.mv.scene_open)
      {
#if DEVELOPMENT
         game_device_data.mv.stats.ended_by = uint32_t(original_shader_hashes.pixel_shaders[0]);
#endif
         EndScene(native_device, native_device_context, device_data);
      }
      const bool bloom_add = original_shader_hashes.Contains(shader_hashes_BloomAdd);
      PublishUpscaledScene(native_device_context, device_data, bloom_add);
      // The log and bright passes are neither the UI nor the color filter
      if (!bloom_add)
         return DrawOrDispatchOverrideType::None;
      game_device_data.hud_phase = true;
      // SMAA (not when the upscaler antialiased this frame; while the bridge's helper starts it stays) then RCAS on the frame right after
      // the bloom add: the HUD draws into the same target next
      const bool smaa = g_smaa_enable && !device_data.has_drawn_sr;
      if ((!smaa && g_rcas_sharpness <= 0.f) || !original_draw_dispatch_func || !*original_draw_dispatch_func)
         return DrawOrDispatchOverrideType::None;
      // Core binds these for a replaced shader only after this returns, and the bloom add's replacement reads the settings
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaData);
      updated_cbuffers = true;
      (*original_draw_dispatch_func)();

      ComPtr<ID3D11RenderTargetView> target_rtv;
      native_device_context->OMGetRenderTargets(1, target_rtv.put(), nullptr);
      if (!target_rtv)
         return DrawOrDispatchOverrideType::Replaced;
      if (smaa && SnapshotScene(native_device, native_device_context, &game_device_data, target_rtv.get()))
      {
         DrawSMAAOnScene(native_device, native_device_context, device_data, target_rtv.get());
      }
      // RCAS after SMAA, on a snapshot of its output
      if (g_rcas_sharpness > 0.f)
      {
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (PrepareRCAS(native_device, device_data) && SnapshotScene(native_device, native_device_context, &game_device_data, target_rtv.get()))
         {
            DrawRCAS(native_device_context, device_data, game_device_data.scene_srv.get(), target_rtv.get(), g_rcas_sharpness);
         }
      }
      return DrawOrDispatchOverrideType::Replaced;
   }

   void UpdateLumaInstanceDataCB(CB::LumaInstanceDataPadded& data, CommandListData& cmd_list_data, DeviceData& device_data) override
   {
      data.GameData = GetGameDeviceData(device_data).color_filter_continuation;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.msaa_active = std::exchange(game_device_data.msaa_resolved, false);
      game_device_data.hud_phase = false;
      game_device_data.after_frame_copy = false;

      game_device_data.scene_upscaled = false;
      game_device_data.published_scene_copy = nullptr;

      // DLAA/FSR/XeSS/Luma TAA: the history restarts after any frame it didn't draw (menus, loading, just picked); the selection and the
      // motion vector state are fixed here for the next frame. The game's MSAA (a multisampled scene) and an unknown exe (no frame
      // camera) keep them off.
      game_device_data.mv_jitter_allowed = device_data.has_drawn_sr;
      game_device_data.sr_active = LatchSRFrame(device_data) && !game_device_data.msaa_active;
      bool mv_active = (game_device_data.sr_active || g_mv_enable) && !game_device_data.msaa_active && GetKnownExeImage();
      // The frame camera's hooks, on first use (not from DllMain: MinHook suspends the other threads)
      if (mv_active && !replay_set_projection.target)
      {
         const uint8_t* const image = GetKnownExeImage();
         uint8_t* const record = const_cast<uint8_t*>(image) + (EXE_RECORD_SET_PROJECTION - EXE_IMAGE_BASE);
         uint8_t* const replay = const_cast<uint8_t*>(image) + (EXE_SET_PROJECTION_COMMAND - EXE_IMAGE_BASE);
         if ((!record_set_projection.target && !MinHook::Attach(&record_set_projection, record, &OnRecordSetProjection)) || !MinHook::Attach(&replay_set_projection, replay, &OnReplaySetProjection))
         {
            static bool logged = false;
            if (!std::exchange(logged, true))
            {
               reshade::log::message(reshade::log::level::warning, "[RE4] The frame camera's hooks failed: motion vectors stay off");
            }
            mv_active = false;
         }
      }
      // A picked upscaler without motion vectors (unknown exe, the hooks failed) shows as failed in the settings and draws nothing
      if (game_device_data.sr_active && !mv_active)
      {
         device_data.sr_suppressed = true;
         game_device_data.sr_active = false;
      }
      // The uploads the buffer hooks missed while motion vectors were off make every earlier copy stale
      if (!game_device_data.mv.active.exchange(mv_active) && mv_active)
      {
         game_device_data.mv.constants.Restart();
      }
      // None picked: Core stopped the SR bridge's helper ("ReleaseResources"), our upscaler inputs and output go too, and with the motion
      // vectors off their resources (taken again at the next scene, so a resize doesn't keep them alive)
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false))
      {
         game_device_data.ReleaseSRInputs();
         game_device_data.sr_scene.reset();
         game_device_data.sr_scene_srv.reset();
         if (!mv_active)
         {
            const std::unique_lock lock(game_device_data.mv.mutex);
            game_device_data.mv.ReleaseSceneResources();
         }
      }
      game_device_data.mv.constants.TrimPool(game_device_data.mv.active);
      // SMAA's resources go once it stopped running (MEM-11)
      if (game_device_data.smaa_metrics_buffer && cb_luma_global_settings.FrameIndex - game_device_data.smaa_frame > IDLE_RELEASE_FRAMES)
      {
         ReleaseSMAAIntermediates(device_data);
         game_device_data.smaa_predication_srv.reset();
         game_device_data.smaa_predication_uav.reset();
         game_device_data.smaa_predication.reset();
         game_device_data.smaa_metrics_buffer.reset();
      }
      // The reactive masks go once the fill stopped writing them (DLSS, the masks off)
      if (game_device_data.mv.reactive_target && cb_luma_global_settings.FrameIndex - game_device_data.mv.sr_reactive_frame > IDLE_RELEASE_FRAMES)
      {
         const std::unique_lock lock(game_device_data.mv.mutex);
         game_device_data.mv.ReleaseReactiveMasks();
      }
      // A scene nothing ended (no bloom chain: menus, inventory, map) ends here: its state (and its jitter) must not reach the next
      // frame's draws
      game_device_data.mv.scene_open = false;
      game_device_data.mv.scene_done = false;
      game_device_data.mv.frame_ended = true;
      game_device_data.mv.fill_pending = false;
      // The upscalers' mip bias, once the upscaler draws (Core biases the upgraded samplers)
      SetTextureMipLodBias(nullptr, device_data,
         ((game_device_data.sr_active && game_device_data.mv_jitter_allowed) ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
#if DEVELOPMENT
      game_device_data.mv.stats.constants_pool = uint32_t(game_device_data.mv.constants.pool.size());
      game_device_data.mv.bound_states.check = g_bound_state_check;
      game_device_data.mv.bound_states.shadow_targets_and_shaders = g_bound_state_shadow;
      game_device_data.mv.vertex_copy_batch = g_vertex_copy_batch;
      game_device_data.mv.stream_previous_vertices = g_mv_previous_vertices;
      game_device_data.mv.stats.bound_state_mismatches += std::exchange(game_device_data.mv.bound_states.mismatches, 0);
      game_device_data.mv.last_stats = std::exchange(game_device_data.mv.stats, {});
      game_device_data.last_camera_agreeing_draws = std::exchange(game_device_data.camera_agreeing_draws, 0);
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
            device_data.debug_draw_texture_size = {game_device_data.mv.scene_size.x, game_device_data.mv.scene_size.y, 1, 1};
         }
         else if (device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == game_device_data.mv.texture.get() || device_data.debug_draw_texture.get() == game_device_data.mv.reactive.get()))
         {
            device_data.debug_draw_texture = nullptr;
         }
      }
#endif
   }

   // The game's MSAA resolves of the fp16 mirrors (Core calls this for the mirrors only), with Core's weighted resolve; a pair it can't
   // bind keeps the hardware's. The one that shows is the bloom chain's input: the bloom add redraws the frame from it.
   bool OverrideResolveTextureRegion(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, uint64_t dst_resource, uint64_t src_resource, DXGI_FORMAT format) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.msaa_resolved = true;
      if (!g_msaa_resolve_enable || format != DXGI_FORMAT_R16G16B16A16_FLOAT)
         return false;
      // Held through the draw so a shader reload can't release them mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!DrawMSAAResolve(native_device, native_device_context, device_data, reinterpret_cast<ID3D11Resource*>(src_resource), reinterpret_cast<ID3D11Resource*>(dst_resource), format))
         return false;
#if DEVELOPMENT
      game_device_data.msaa_resolves++;
#endif
      return true;
   }

   void LoadConfigs() override
   {
      reshade::get_config_value(nullptr, NAME, "MSAAResolveEnable", g_msaa_resolve_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", gs.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "ColorFilterStrength", gs.ColorFilterStrength);
      reshade::get_config_value(nullptr, NAME, "FrameBlending", gs.FrameBlending);
      reshade::get_config_value(nullptr, NAME, "GameGammaCRT", gs.GameGammaCRT);
      reshade::get_config_value(nullptr, NAME, "WhitePointD93", gs.WhitePointD93);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;

      ImGui::SeparatorText("Anti-Aliasing");
      const auto& gd = GetGameDeviceData(device_data);
      const bool msaa_active = gd.msaa_active;
      if (device_data.sr_type != SR::Type::None && msaa_active)
      {
         ImGui::TextColored(ImVec4(1.f, 0.8f, 0.f, 1.f), "MSAA is on: DLAA, FSR, XeSS and Luma TAA need Anti-Aliasing off in the game's options.");
      }
      // The resolve acts only with the game's MSAA on
      ImGui::BeginDisabled(!msaa_active);
      DrawSettingCheckbox("Luma MSAA Enable", "MSAAResolveEnable", &g_msaa_resolve_enable, true,
         "Replaces the game's MSAA with a more accurate one (smoother edges between dark and bright areas; requires Anti-Aliasing enabled in the game's options; not used with DLSS/FSR/XeSS or Luma TAA).", !msaa_active);
      ImGui::EndDisabled();
      // The upscaler (Super Resolution, in the Settings tab) replaces SMAA: greyed, its value kept
      ImGui::BeginDisabled(gd.sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Adds SMAA anti-aliasing on top of the game's own MSAA (or alone with it off; not used with DLSS/FSR/XeSS or Luma TAA).", gd.sr_active);
      ImGui::EndDisabled();
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");

      ImGui::SeparatorText("Grade");
      const auto draw_two_position_slider = [](const char* label, const char* key, float* value, const char* default_name, const char* alternate_name, const char* tooltip)
      {
         int position = (*value > 0.5f ? 1 : 0);
         bool changed = ImGui::SliderInt(label, &position, 0, 1, (position == 1 ? alternate_name : default_name), ImGuiSliderFlags_NoInput);
         if (changed)
         {
            *value = float(position);
         }
         if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
         {
            ImGui::SetTooltip("%s", tooltip);
         }
         changed |= DrawResetButton<float, false>(*value, 0.f, key);
         if (changed)
         {
            reshade::set_config_value(nullptr, LUMA_SETTINGS_SECTION, key, *value);
         }
      };
      draw_two_position_slider("Game Gamma", "GameGammaCRT", &gs.GameGammaCRT, "2.2", "2.35", "Darkens shadows and midtones as on a CRT (2.2 = vanilla, 2.35 = typical CRT).");
      draw_two_position_slider("White Point", "WhitePointD93", &gs.WhitePointD93, "D65", "D93",
         "Color temperature of white (D65 = vanilla, D93 = the cooler, bluer white of Japanese CRT displays; dims the image in SDR).");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f,
         "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");
      DrawSettingSlider("Color Grading Intensity", "ColorFilterStrength", &gs.ColorFilterStrength, gs_def.ColorFilterStrength, 0.f, 1.f,
         "Strength of the game's own color grading (1 = vanilla, 0 = neutral; requires Color Filter enabled in the game's options).");

      ImGui::SeparatorText("Bloom");
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &gs.BloomIntensity, gs_def.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

      ImGui::SeparatorText("Effects");
      DrawSettingSlider("Frame Blending", "FrameBlending", &gs.FrameBlending, gs_def.FrameBlending, 0.f, 1.f,
         "How much of the previous frame the game blends into the current one, which trails the scene and the HUD in motion, when Motion Blur is enabled in the game's options (1 = vanilla, 0 = off).");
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
      ImGui::SeparatorText("Motion Vectors (DLSS/FSR/Luma TAA)");
      ImGui::Checkbox("MV Enable", &g_mv_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Draws the scene with the motion vector shaders without an upscaler. The image must not change; the debug view is\nblack with a static camera and lights up only what moves. Not saved.");
      }
      ImGui::Checkbox("MV Debug View", &g_mv_debug_view);
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      ImGui::Checkbox("Reactive Mask Debug View", &g_sr_reactive_debug_view);
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Resident Evil 4 (2005)\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3/4, XeSS or Luma TAA, SMAA and a more accurate MSAA.\n"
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
                  "\nAMD FidelityFX (RCAS + FSR)"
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
      Globals::SetGlobals(cleared_project_name, "Resident Evil 4 (2005) Luma mod", "", mod_version);

      // The exe has no DPI awareness manifest: with display scaling Windows virtualizes the resolution the game sees
      force_ignore_dpi = true;

      game = new ResidentEvil4();

      // The game asks for exclusive fullscreen, which the scRGB swapchain can't take. As in the other dgVoodoo mods, "force_borderless"
      // also covers leaving fullscreen, so the window can't come back with a title bar.
      prevent_fullscreen_state = true;
      force_borderless = true;

      // HDR: no tonemap and every target RGBA8, so what the frame keeps above 1 is the signal
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;

      // Indirect, by writer: dgVoodoo's own creation formats must stay. The back buffer is mirrored at the first draw of a keyed pass
      // (see "back_buffer_writer_pixel_shaders"); the chain then carries the copies the post passes read.
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      enable_indirect_texture_format_upgrades = true;
      texture_format_upgrades_on_creation = false;
      enable_chain_indirect_texture_format_upgrades = ChainTextureFormatUpgradesType::DirectAndIndirectDependencies;
      texture_upgrade_formats = {
         reshade::api::format::r8g8b8a8_typeless, // dgVoodoo's D3D9 A8R8G8B8 surfaces
      };
      // "No1Px": dgVoodoo fills unused SRV slots with 1x1 placeholders, which pass the aspect filter
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;

      // The upscalers' mip bias reaches only upgraded samplers, as in the other dgVoodoo mods; "force_upgrade_linear_samplers" also gives
      // the trilinear ones the bias (Core rewrites only anisotropic samplers otherwise, TW2)
      enable_samplers_upgrade = true; // Read at boot only: it can't change after device creation
      samplers_upgrade_mode = 4;
      force_upgrade_linear_samplers = true;

      for (const uint32_t hash : back_buffer_writer_pixel_shaders)
      {
         auto_texture_format_upgrade_shader_hashes[hash] = {.rtv_slots = {0}};
      }
      for (const auto* shader_hashes : {&shader_hashes_BloomAdd, &shader_hashes_FrameBlend, &shader_hashes_ColorFilter, &shader_hashes_UITexture, &shader_hashes_UIColor})
      {
         for (const uint32_t hash : shader_hashes->pixel_shaders)
         {
            auto_texture_format_upgrade_shader_hashes[hash] = {.rtv_slots = {0}};
         }
      }
      // Each "<Name>_0x########.ps_5_0.hlsl" takes its hashes from its list (see "shader_hashes_BloomAdd")
      for (const auto& [name, list] : std::initializer_list<std::pair<const char*, const ShaderHashesList<>*>>{
              {"BloomAdd", &shader_hashes_BloomAdd},
              {"FrameBlend", &shader_hashes_FrameBlend},
              {"ColorFilter", &shader_hashes_ColorFilter},
           })
      {
         for (const uint32_t hash : list->pixel_shaders)
         {
            redirected_shader_hashes[name].insert(Shader::Hash_NumToStr(hash));
#if DEVELOPMENT
            forced_shader_names.emplace(hash, name);
#endif
         }
      }

      shader_defines_data.append_range(std::vector<ShaderDefineData>{
         {"TONEMAP_TYPE", '1', true, false, "0 - SDR: Vanilla (clipped reference)\n1 - HDR: C-infinity display map + MacLeod-Boynton hue emulation; SDR: rolloff to white from 0.8", 1},
      });
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

#if DEVELOPMENT
      forced_shader_names.emplace(0x3F3959D6, "Video (Sofdec)");
      forced_shader_names.emplace(0x6FB85F07, "Video (Sofdec)");
      forced_shader_names.emplace(0x880A17D3, "dgVoodoo Present Blit");
      forced_shader_names.emplace(0x97C61073, "dgVoodoo Present Blit (Gamma Ramp)");
#endif
   }

   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      reshade::unregister_event<reshade::addon_event::create_resource>(ResidentEvil4::OnCreateResource);
      ResidentEvil4::SetEvents(false);
   }

   CoreMain(hModule, ul_reason_for_call, lpReserved);

   // Once per dll load: "OnInit" can run twice
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      reshade::register_event<reshade::addon_event::create_resource>(ResidentEvil4::OnCreateResource);
      ResidentEvil4::SetEvents(true);

      // Without LARGE_ADDRESS_AWARE the highest user address stays under 2 GB
      SYSTEM_INFO sys_info = {};
      GetSystemInfo(&sys_info);
      if (reinterpret_cast<uintptr_t>(sys_info.lpMaximumApplicationAddress) < 0x80000000u)
      {
         reshade::log::message(reshade::log::level::warning,
            "[Luma] RE4: this executable is NOT large-address-aware, so the process is capped at 2 GB of address space. dgVoodoo's "
            "copies, Luma's fp16 mirrors and the game's MSAA share it: expect out of memory crashes at high resolutions. Patch the "
            "LARGE_ADDRESS_AWARE bit (re4_tweaks patches the exe itself), or turn the game's MSAA off.");
      }
   }

   return TRUE;
}
