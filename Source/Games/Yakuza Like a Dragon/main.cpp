#define GAME_YAKUZA_LIKE_A_DRAGON 1

#define DISABLE_AUTO_DEBUGGER 1

#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1
#define ENABLE_RCAS 1
#define ENABLE_LUMA_TAA 1

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\minhook.h"
#include "..\..\Core\includes\motion_vector_patch.h" // FSR's masks: "PatchPixelShaderReactive"

#include "PreviousPositions.h"

static float g_rcas_sharpness = 0.f;
#if DEVELOPMENT
static bool g_sr_reactive_enable = true;
static float g_sr_reactive_scale = 1.f;      // The draws' reactivity, scaled
static float g_sr_reactive_threshold = 0.5f; // Under it 0, over it 0.9; 0: the scaled reactivity, capped at 0.9 ("WriteFsrMasks")
static int g_mv_debug_view = MV_DEBUG_VIEW_OFF;
// Multiply what the upscaler gets, to confirm the signs (1 = as shipped)
static float g_sr_jitter_scale = 1.f;
static float g_sr_mv_scale = 1.f;
#else
constexpr bool g_sr_reactive_enable = true;
constexpr float g_sr_reactive_scale = 1.f;
constexpr float g_sr_reactive_threshold = 0.5f;
#endif

struct YakuzaLikeADragonDeviceData final : public GameDeviceData
{
   // The upscaler runs on the immediate context only, but the TAA it replaces records on a deferred one. So its command list is split at
   // "ps_taa": when the game executes the rest, the first part runs, then the upscaler (see "OnExecuteSecondaryCommandList").
   struct SRSplit
   {
      com_ptr<ID3D11CommandList> partial;
      com_ptr<ID3D11CommandList> remainder; // Held so its address (the pending split's key) can't be reused
      com_ptr<ID3D11ShaderResourceView> color_srv;
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11Buffer> quads; // The context's ring of fullscreen quad vertices
      TextureViews output;
      TextureViews motion_vectors;
      TextureViews device_depth;
      TextureViews float_motion_vectors;
      TextureViews blended_motion_vectors;
      TextureViews draws_mask; // Null without the masks
      TextureViews reactive_mask;
      TextureViews transparency_mask;
      uint2 size = {};
      std::array<float, 2> jitter = {};
      bool reset = false;
      uint32_t frame = 0; // Finished in
      // As in the main menu, unless the game's camera constants were seen
      float vertical_fov = 0.892f;
      float near_plane = 0.1f;
      float far_plane = 1600.f;
   };

   std::atomic<bool> has_drawn_present = false; // Draws can come from the game's deferred contexts
   bool frame_latency_lowered = false;
   std::atomic<bool> has_drawn_color_correction = false; // Ever
   uint32_t frames_without_color_correction = 0;

   std::atomic<bool> has_drawn_taa = false; // This frame
   PreviousPositions previous_positions;

   std::atomic<bool> sr_active = false;         // Taken at present
   std::atomic<bool> scene_depth_found = false; // This frame
   std::shared_mutex sr_resources_mutex;
   com_ptr<ID3D11Resource> scene_depth; // The G-buffer's
   com_ptr<ID3D11ShaderResourceView> scene_depth_srv;
   TextureViews sr_output;
   TextureViews sr_motion_vectors;
   TextureViews sr_device_depth;
   // The patched G-buffer pixel shaders' float motion vectors (slot 5, read by the decode at t2), sized like the scene by "StartSuperResolution"
   TextureViews sr_float_motion_vectors;
   com_ptr<ID3D11Resource> float_motion_vectors_source;  // The g_buffer4 they are drawn next to (same size, 1 sample)
   std::unordered_map<uint64_t, SRSplit> pending_splits; // By the game's command list (the remainder), until executed
   // The blended draws' motion vectors (slot 6, read by the decode at t3), sized like the scene by "StartSuperResolution"
   TextureViews sr_blended_motion_vectors;
   com_ptr<ID3D11Resource> scene_color; // The scene the upscaler read last (the TAA's input): the blended draws' RT0
   // FSR's, Luma TAA's and XeSS's masks (FSR-Best-Practices FMSK): what the blended draws without motion vectors wrote (R8G8, slot 7, cleared
   // with the blended target, see "DrawWithReactiveMask"), and the decode's reactive and transparency & composition outputs (R8)
   TextureViews sr_draws_mask;
   TextureViews sr_reactive_mask;
   TextureViews sr_transparency_mask;
   com_ptr<ID3D11Buffer> sr_reactive_constants; // The decode's b0: scale, threshold
   std::atomic<bool> reactive_active = false;   // Taken at present
   struct PatchedPixelShader
   {
      com_ptr<ID3D11PixelShader> shader; // Null if refused
      std::string refusal;
      std::atomic<bool> refusal_logged = false;
   };
   std::shared_mutex reactive_shaders_mutex;
   std::array<std::unordered_map<uint32_t, PatchedPixelShader>, 5> reactive_pixel_shaders; // By "ReactiveMode", then hash

   std::atomic<bool> float_motion_vectors_active = false;   // Taken at present
   std::atomic<bool> blended_motion_vectors_active = false; // Taken at present
   // The target the game's clear of g_buffer4 cleared last, and in which frame: any other one, or none this frame or the last, the decode
   // clears first. Clears and the decode are recorded on different threads, so the decode can be recorded first, or after the present
   // that follows the clear, though it executes after it
   struct TargetClear
   {
      const ID3D11Texture2D* texture = nullptr; // Only compared
      uint32_t frame = 0;

      bool IsFresh(const ID3D11Texture2D* target, uint32_t current_frame) const
      {
         return texture == target && int32_t(current_frame - frame) <= 1;
      }
   };
   struct TargetClears
   {
      std::shared_mutex mutex;
      TargetClear float_motion_vectors;
      TargetClear blended_motion_vectors;
      TargetClear draws_mask;
   };
   TargetClears target_clears;
   std::shared_mutex float_motion_vector_shaders_mutex;
   std::unordered_map<uint32_t, PatchedPixelShader> float_motion_vector_shaders; // By pixel shader hash, their addresses stay
   std::shared_mutex blended_motion_vector_shaders_mutex;
   std::unordered_map<uint64_t, PatchedPixelShader> blended_motion_vector_shaders; // By pixel shader hash, then vertex shader hash (0 for none)
   std::atomic<uint32_t> frame = 0;                                                // Advanced at present

   SRSplit split;                           // Only for the thread recording "split_context"
   std::atomic<uint64_t> split_context = 0; // From "ps_taa_adjust" to the end of its command list
   // Immediate context only
   com_ptr<ID3D11Texture2D> sr_drawn_output;
   TextureViews sr_exposure; // 1x1
   std::atomic<uint32_t> sr_refusals_logged = 0;
#if DEVELOPMENT
   uint32_t sr_draws = 0;
   uint32_t sr_no_constants = 0;
   // Trap for the black flash entering battles: since load
   std::atomic<uint32_t> sr_events = 0;      // Resets, upscaler failures and refused frames, from any context
   uint32_t sr_events_reported = 0;          // Copied at present
   com_ptr<ID3D11Resource> canvas_companion; // The tonemap's fp16 canvas, last drawn (under "sr_resources_mutex")
   std::atomic<uint32_t> sr_refusals = 0;    // This frame's reasons to keep the game's TAA (bits, see "StartSuperResolution")
   uint32_t last_frame_sr_refusals = 0;
   uint32_t sr_dark_frames = 0;
   std::atomic<uint32_t> sr_frames_to_follow = 0; // After an event, the dark output check logs its means
   std::shared_mutex sr_trap_log_mutex;
   uint64_t sr_trap_log_second = 0;
   uint32_t sr_trap_log_lines = 0;
   // Single texels of the upscaler's source and output, read back later so a map never waits. Immediate context only
   struct DarkOutputProbe
   {
      std::array<com_ptr<ID3D11Texture2D>, 3> source;
      std::array<com_ptr<ID3D11Texture2D>, 3> output;
      std::array<std::optional<uint32_t>, 3> frames; // Recorded in
      uint32_t next = 0;
      bool unsupported_format_logged = false;
   };
   DarkOutputProbe dark_output_probe;
   enum MotionVectorCounter
   {
      FLOAT_DRAWS,            // Patched draws with the target bound
      FLOAT_REFUSED,          // Draws with g_buffer4 at slot 4 and an unpatched shader
      FLOAT_CLEARED,          // With the game's clear of g_buffer4
      FLOAT_SPLIT_CLEARED,    // By the decode, the game's clear not seen
      BLENDED_DRAWS,          // Patched draws with the target bound
      BLENDED_REFUSED,        // Draws into the scene of a listed shader without it: refused patch, or other targets bound
      GRASS_PREVIOUS_COPIES,  // Of the grass instances, before their update
      GS_PATCHED_DRAWS,       // Fur and diamond draws with the patched geometry shader
      REACTIVE_DRAWS,         // Blended draws into the scene with the mask target bound
      CANVAS_UNLISTED_WRITES, // Draws into a texture with a canvas companion by a pass outside "RedirectCanvas": its readers read a stale companion
      MV_COUNTER_COUNT,
   };
   std::array<std::atomic<uint32_t>, MV_COUNTER_COUNT> mv_counters = {};
   std::array<uint32_t, MV_COUNTER_COUNT> last_frame_mv_counters = {};
#endif
};

class YakuzaLikeADragon final : public Game
{
   static constexpr uint32_t PRESENT_HASH = 0x814A9A6B; // ps_render_fb
   static constexpr uint32_t COLOR_CORRECTION_HASH = 0xEE858EE5;
   static constexpr uint32_t TAA_ADJUST_HASH = 0xB93512B6;    // ps_taa_adjust: removes the jitter from the scene, with a blur
   static constexpr uint32_t TAA_HASH = 0x33778CAE;           // ps_taa
   static constexpr uint32_t TAA_SHARPNESS_HASH = 0xC054F10E; // ps_taa_sharpness: the TAA's output back into the scene
   // Why a frame keeps the game's TAA (bits, as in the "[YLAD SR]" log and "sr.refusals")
   enum SRRefusal : uint32_t
   {
      SR_REFUSAL_IMMEDIATE_CONTEXT = 1,
      SR_REFUSAL_NO_CONSTANTS = 2, // The game's jitter constants not seen yet
      SR_REFUSAL_TEXTURES = 4,     // Scene or our textures
      SR_REFUSAL_DEPTH = 8,
      SR_REFUSAL_SHADERS = 16, // Still loading
      SR_REFUSAL_VERTEX_BUFFER = 32,
   };
   static constexpr UINT PASS_CB_SLOT = 9;
   static constexpr float FLOAT_MOTION_VECTORS_CLEAR[4] = {MotionVectorPatches::float_motion_vector_not_written, MotionVectorPatches::float_motion_vector_not_written};
   // Nothing drawn: all of the opaque motion
   static constexpr float BLENDED_MOTION_VECTORS_CLEAR[4] = {0.f, 0.f, 0.f, 1.f};
   static constexpr float DRAWS_MASK_CLEAR[4] = {};
   static constexpr UINT CAMERA_CB_SLOT = 12;

   // Draws into the scene without motion vectors in the G-buffer, by pixel shader (see "DrawWithBlendedMotionVectors"): glass, sky, wires,
   // unlit, eyes; with their vertex shader's clip positions
   static constexpr uint32_t BLENDED_PIXEL_SHADERS[] = {
      // rs_b1d*, rs_b2*, rs_o1x*, sd_b1dz*
      0xFFEC6838, 0x75FE12D6, 0x2C088483, 0x595330E6, 0x1A8A5F76, 0x3B15C14E, 0x16990662, 0x41331875, 0x3106F671, 0x8F35952E, 0x7BF8557A, 0xCA46A1AC,
      0x0C8F4642, 0x34A4EDED, 0x3D9DAA57, 0xE8FC5BDD, 0x5F070FB0, 0xD5B08180, 0xBAA43671, 0xBF90A513, 0x55984530,
      // fx_glass_water, fx_glass_water_bf (their vertex shaders get added clip positions)
      0x16142C8C, 0x4E01EFB0, 0xAE2C722A, 0x4A079FE5, 0xA39C639E, 0xF44B03E2, 0xADBB374B, 0xF330C23E, 0x820C1BF5, 0xD4B3DDD3,
      // fx_iris, fx_mahjong, fx_mirror_skin (added), fx_sea_reflected_caustics (added)
      0x862F9694, 0x18708F92, 0xA7D52752, 0x5F3F9EF0};
   // The sea: no clip positions, it requests the camera's motion at its depth. Its offscreen passes don't draw into the scene.
   static constexpr uint32_t SEA_PIXEL_SHADERS[] = {
      0xF7329952, 0x76D9AD5F, 0x2579AA70, 0x8DA20DFB, 0xFA73FAD7, 0xE640EF83, 0xE24FB276, 0xAADF2067, 0xE5A557E8, 0xE8E2CE75, 0x4645DAA7, 0xFCCD2B97,
      0x11D0D1DD, 0x24B011CC, 0xEF344EB4, 0x94DB4061, 0xF23920D0, 0x9EE87589, 0xE0808214, 0x82F83020, 0x96E2D3EE, 0x8E3AAA28, 0x7FC59CA2, 0x19DF86EA};
   static constexpr uint32_t GRASS_INSTANCES_HASH = 0x6698A018;                           // Bends the grass instances (t20 of its draws) as u0
   static constexpr uint32_t GRASS_VERTEX_SHADERS[] = {0x55B9D26D, 0x6EAE93CE};           // Read last frame's instances (t30) when patched
   static constexpr uint32_t FUR_VERTEX_SHADERS[] = {0x94489F6F, 0x1D411CE4, 0xF5553424}; // Before "FUR_GEOMETRY_SHADER"
   static constexpr uint32_t DIAMOND_VERTEX_SHADER = 0xEAFEF156;                          // Before "DIAMOND_GEOMETRY_SHADER"
   static constexpr uint32_t FUR_GEOMETRY_SHADER = 0x084E049E;                            // The fur strands
   static constexpr uint32_t DIAMOND_GEOMETRY_SHADER = 0xB20A0427;                        // The diamonds

   // The views of a canvas texture's fp16 companion, attached to the texture itself: they go away with it
   static constexpr GUID CANVAS_RTV_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x01}};
   static constexpr GUID CANVAS_SRV_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x02}};
   // The same for the grass instances' copy (on their buffer, its view on the game's view, its copy state on the copy) and the patched
   // geometry shaders (its bytecode and itself on the game's one, the game's one, not referenced, on the patched one)
   static constexpr GUID GRASS_PREVIOUS_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x03}};
   static constexpr GUID GRASS_PREVIOUS_SRV_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x04}};
   static constexpr GUID GRASS_COPY_STATE_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x05}};
   static constexpr GUID PATCHED_GEOMETRY_SHADER_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x06}};
   static constexpr GUID GAME_GEOMETRY_SHADER_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x07}};
   static constexpr GUID PATCHED_GEOMETRY_CODE_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x08}};
   // On the game's dynamic buffers it ever appended to (NO_OVERWRITE)
   static constexpr GUID RING_BUFFER_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x09}};
   // The rings the recording thread's command list mapped so far: the split discards them again. Cleared when the list closes, and at
   // present for the immediate context's thread
   static inline thread_local std::vector<com_ptr<ID3D11Buffer>> mapped_buffers;
   std::shared_mutex canvas_mutex; // Creation only: the passes are recorded on several deferred contexts
#if DEVELOPMENT
   static inline std::atomic<bool> canvas_unlisted_write_logged = false;
   bool upgrade_canvas = true;
   bool complete_motion_vectors = true;
   bool float_motion_vectors = true;
   bool blended_motion_vectors = true;
#endif

   static YakuzaLikeADragonDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<YakuzaLikeADragonDeviceData*>(device_data.game);
   }

   template <typename View>
   static com_ptr<View> FindCanvasView(ID3D11Resource* original, const GUID& guid)
   {
      com_ptr<View> view;
      UINT size = sizeof(View*);
      original->GetPrivateData(guid, &size, &view);
      return view;
   }

   // Returns null if the view's texture has no companion (and "create" is false)
   template <typename View>
   com_ptr<View> GetCanvasView(ID3D11Device* native_device, ID3D11View* original_view, const GUID& guid, bool create)
   {
      if (!original_view)
         return {};
      com_ptr<ID3D11Resource> original;
      original_view->GetResource(&original);
      if (auto view = FindCanvasView<View>(original.get(), guid); view || !create)
         return view;

      const std::unique_lock lock(canvas_mutex);
      if (auto view = FindCanvasView<View>(original.get(), guid))
         return view;

      com_ptr<ID3D11Texture2D> original_texture;
      if (FAILED(original->QueryInterface(&original_texture)))
         return {};
      D3D11_TEXTURE2D_DESC desc;
      original_texture->GetDesc(&desc);
      desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
      desc.MipLevels = 1;
      desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
      desc.MiscFlags = 0;
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11ShaderResourceView> srv;
      if (SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &texture)) && SUCCEEDED(native_device->CreateRenderTargetView(texture.get(), nullptr, &rtv)) && SUCCEEDED(native_device->CreateShaderResourceView(texture.get(), nullptr, &srv)))
      {
         original->SetPrivateDataInterface(CANVAS_RTV_GUID, rtv.get());
         original->SetPrivateDataInterface(CANVAS_SRV_GUID, srv.get());
      }
      return FindCanvasView<View>(original.get(), guid);
   }

#if DEVELOPMENT
   // The companion is redirected to whenever it exists: a pooled texture that held the canvas and now holds something else would be read from
   // its stale companion. Record-time freshness flags can't fix that (the lists record out of order), so the writes outside "RedirectCanvas"
   // (draws, dispatches, copies) into a texture with a companion are only trapped. "target": the texture or a view of it.
   static void CountUnlistedCanvasWrite(YakuzaLikeADragonDeviceData* game_device_data, ID3D11DeviceChild* target, const char* writer, uint32_t hash)
   {
      if (!target)
         return;
      com_ptr<ID3D11Resource> resource;
      if (com_ptr<ID3D11View> view; SUCCEEDED(target->QueryInterface(&view)))
      {
         view->GetResource(&resource);
      }
      else
      {
         target->QueryInterface(&resource);
      }
      if (!resource || !FindCanvasView<ID3D11RenderTargetView>(resource.get(), CANVAS_RTV_GUID))
         return;
      game_device_data->mv_counters[YakuzaLikeADragonDeviceData::CANVAS_UNLISTED_WRITES]++;
      if (!canvas_unlisted_write_logged.exchange(true))
      {
         reshade::log::message(reshade::log::level::warning, std::format("[YLAD Canvas] {} {:#010x} writes a canvas texture without its companion", writer, hash).c_str());
      }
   }

   static bool OnCopyIntoCanvas(reshade::api::command_list* cmd_list, reshade::api::resource dest)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (device_data && device_data->game)
      {
         CountUnlistedCanvasWrite(&GetGameDeviceData(*device_data), reinterpret_cast<ID3D11Resource*>(dest.handle), "copy", 0);
      }
      return false;
   }
   static bool OnCopyResourceCanvasTrap(reshade::api::command_list* cmd_list, reshade::api::resource source, reshade::api::resource dest)
   {
      return OnCopyIntoCanvas(cmd_list, dest);
   }
   static bool OnCopyTextureRegionCanvasTrap(reshade::api::command_list* cmd_list, reshade::api::resource source, uint32_t source_subresource, const reshade::api::subresource_box* source_box, reshade::api::resource dest, uint32_t dest_subresource, const reshade::api::subresource_box* dest_box, reshade::api::filter_mode filter)
   {
      return OnCopyIntoCanvas(cmd_list, dest);
   }
#endif

   // The RGBA8 "composite" targets hold the tonemapped image only from the tonemap to the copy into the UI canvas. They come from a pool: in
   // other passes, and other frames, the same textures are the shadow mask or the G-buffer's bit flags, which fp16 breaks (the battle characters
   // turned transparent). So only the passes that use them as the canvas get the fp16 companion, not Core's mirrors, which follow the texture.
   // The pause copies the canvas through more of them (a frozen frame, the blurred menu background): a copy of the canvas is a canvas too.
   void RedirectCanvas(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, [[maybe_unused]] YakuzaLikeADragonDeviceData* game_device_data, uint32_t pixel_shader_hash)
   {
      bool reads = false;
      bool writes = false;
      bool creates = false;
      switch (pixel_shader_hash)
      {
      case COLOR_CORRECTION_HASH:
         writes = creates = true;
         break;
      case 0x90FA725A: // fx_ldr_effect: vignette (vg) and chromatic aberration (ca) permutations
      case 0xA8768A02:
      case 0x44915BAD:
      case 0xDA565AAF:
      case 0xF523AAFC:
      case 0xE77244FA:
      case 0x201C4509:
      case 0x9BC6625B:
         reads = writes = creates = true;
         break;
      case 0xA37D9749: // ps_particle_glare
      case 0x26788653: // ps_overlay_movie
         writes = true;
         break;
      case 0xB236AEE0: // Plain copy: the canvas into the UI's
      case 0x406B1825: // Textured quad of the UI: the pause's copies
      case 0x363B72EF: // ps_vfx_transition_capture
      case 0xB0D199DC: // fx_vfx_transition_crossfade
         reads = writes = true;
         break;
      case 0xF772F22B: // Shadow mask blur: the pool's same texture, before the tonemap writes the companion again (menu, battle) [L]
      case 0x6F7B8C9F:
         return;
      default:
#if DEVELOPMENT
      {
         com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], nullptr);
         for (const auto& rtv : rtvs)
         {
            CountUnlistedCanvasWrite(game_device_data, rtv.get(), "pixel shader", pixel_shader_hash);
         }
      }
#endif
         return;
      }

      if (reads)
      {
         com_ptr<ID3D11ShaderResourceView> srv;
         native_device_context->PSGetShaderResources(0, 1, &srv);
         if (auto canvas_srv = GetCanvasView<ID3D11ShaderResourceView>(native_device, srv.get(), CANVAS_SRV_GUID, false))
         {
            native_device_context->PSSetShaderResources(0, 1, &canvas_srv);
            creates = true;
         }
      }
      if (writes)
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(1, &rtv, &dsv);
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
         if (rtv)
         {
            rtv->GetDesc(&rtv_desc);
         }
         if (rtv_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
            return;
         if (auto canvas_rtv = GetCanvasView<ID3D11RenderTargetView>(native_device, rtv.get(), CANVAS_RTV_GUID, creates))
         {
            native_device_context->OMSetRenderTargets(1, &canvas_rtv, dsv.get());
#if DEVELOPMENT
            if (pixel_shader_hash == COLOR_CORRECTION_HASH)
            {
               com_ptr<ID3D11Resource> companion;
               canvas_rtv->GetResource(&companion);
               const std::unique_lock lock(game_device_data->sr_resources_mutex);
               game_device_data->canvas_companion = std::move(companion);
            }
#endif
         }
      }
   }

   // The vertex shaders without a previous clip position whose patch adds one
   static MotionVectorPatches::AddedPreviousPosition GetAddedPreviousPosition(uint32_t vertex_shader_hash)
   {
      switch (vertex_shader_hash)
      {
      case 0x7F4FD1E8: // fx_glass_water
      case 0xA5859704:
      case 0x0AB6DC7B:
      case 0xE22D32CE:
      case 0x44E005A3: // fx_glass_water_bf
      case 0xF046ADEF:
      case 0x2F2AF0A7: // fx_sea_reflected_caustics
      case 0xFA7C07FC: // fx_mirror_skin
         return MotionVectorPatches::AddedPreviousPosition::CLIP;
      case DIAMOND_VERTEX_SHADER:
         return MotionVectorPatches::AddedPreviousPosition::WORLD_IN_TEXCOORD5;
      default:
         return MotionVectorPatches::AddedPreviousPosition::NONE;
      }
   }

   // The bytecode of the game's shader, empty if it isn't known
   static std::vector<uint8_t> ReadShaderCode(DeviceData& device_data, reshade::api::pipeline pipeline)
   {
      const std::shared_lock lock(s_mutex_generic);
      const auto it = device_data.pipeline_cache_by_pipeline_handle.find(pipeline.handle);
      if (it == device_data.pipeline_cache_by_pipeline_handle.end() || !it->second->subobjects_cache)
         return {};
      const auto* const desc = static_cast<const reshade::api::shader_desc*>(it->second->subobjects_cache[0].data);
      const auto* const code = static_cast<const uint8_t*>(desc->code);
      return {code, code + desc->code_size};
   }

   static PreviousPositions::Bound DrawWithPreviousPosition(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t vertex_shader_hash)
   {
      const reshade::api::pipeline pipeline = cmd_list_data.pipeline_state_original_vertex_shader;
      const PreviousPositions::Bound bound = GetGameDeviceData(device_data).previous_positions.OnDraw(native_device, native_device_context, vertex_shader_hash, reinterpret_cast<ID3D11VertexShader*>(pipeline.handle), GetAddedPreviousPosition(vertex_shader_hash), last_draw_dispatch_data, [&]
         { return ReadShaderCode(device_data, pipeline); });
      if (bound != PreviousPositions::Bound::NOT_PATCHABLE)
      {
         cmd_list_data.native_state_changes++;
#if DEVELOPMENT
         Mcp::Annotate(cmd_list_data, bound == PreviousPositions::Bound::PATCHED ? "previous_positions" : "previous_positions_game_vs");
#endif
      }
      return bound;
   }

   // Copy state of the grass instances' copy
   struct GrassCopyState
   {
      uint32_t frame = 0;
      uint32_t copies = 0;
   };

   // Before the grass instances' update (CS 0x6698A018, u0), once a frame per buffer: last frame's instances for the patched grass
   static void CopyPreviousGrassInstances(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, YakuzaLikeADragonDeviceData* game_device_data)
   {
      com_ptr<ID3D11UnorderedAccessView> uav;
      native_device_context->CSGetUnorderedAccessViews(0, 1, &uav);
      com_ptr<ID3D11Resource> resource;
      com_ptr<ID3D11Buffer> instances;
      if (uav)
      {
         uav->GetResource(&resource);
      }
      if (!resource || FAILED(resource->QueryInterface(&instances)))
         return;
      com_ptr<ID3D11Buffer> previous;
      UINT size = sizeof(ID3D11Buffer*);
      instances->GetPrivateData(GRASS_PREVIOUS_GUID, &size, &previous);
      if (!previous)
      {
         D3D11_BUFFER_DESC desc;
         instances->GetDesc(&desc);
         desc.Usage = D3D11_USAGE_DEFAULT;
         desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
         desc.CPUAccessFlags = 0;
         desc.MiscFlags &= D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
         if (FAILED(native_device->CreateBuffer(&desc, nullptr, &previous)))
            return;
         instances->SetPrivateDataInterface(GRASS_PREVIOUS_GUID, previous.get());
      }
      GrassCopyState state;
      size = sizeof(state);
      previous->GetPrivateData(GRASS_COPY_STATE_GUID, &size, &state);
      const uint32_t frame = game_device_data->frame;
      if (state.copies != 0 && state.frame == frame)
         return;
      native_device_context->CopyResource(previous.get(), instances.get());
      state = {.frame = frame, .copies = state.copies + 1};
      previous->SetPrivateData(GRASS_COPY_STATE_GUID, sizeof(state), &state);
#if DEVELOPMENT
      game_device_data->mv_counters[YakuzaLikeADragonDeviceData::GRASS_PREVIOUS_COPIES]++;
#endif
   }

   // Binds last frame's grass instances at t30 for a grass draw, or nothing (its patched shader isn't used then): until its buffer was
   // copied twice (the first copy can be from before the first update) and if it wasn't updated this frame
   static void BindPreviousGrassInstances(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, const YakuzaLikeADragonDeviceData& game_device_data)
   {
      com_ptr<ID3D11ShaderResourceView> instances_srv;
      native_device_context->VSGetShaderResources(MotionVectorPatches::grass_instances_slot, 1, &instances_srv);
      com_ptr<ID3D11ShaderResourceView> previous_srv;
      if (instances_srv)
      {
         com_ptr<ID3D11Resource> instances;
         instances_srv->GetResource(&instances);
         com_ptr<ID3D11Buffer> previous;
         UINT size = sizeof(ID3D11Buffer*);
         instances->GetPrivateData(GRASS_PREVIOUS_GUID, &size, &previous);
         GrassCopyState state;
         size = sizeof(state);
         if (previous && SUCCEEDED(previous->GetPrivateData(GRASS_COPY_STATE_GUID, &size, &state)) && state.copies >= 2 && state.frame == game_device_data.frame)
         {
            size = sizeof(ID3D11ShaderResourceView*);
            instances_srv->GetPrivateData(GRASS_PREVIOUS_SRV_GUID, &size, &previous_srv);
            if (!previous_srv)
            {
               D3D11_SHADER_RESOURCE_VIEW_DESC desc;
               instances_srv->GetDesc(&desc);
               if (SUCCEEDED(native_device->CreateShaderResourceView(previous.get(), &desc, &previous_srv)))
               {
                  instances_srv->SetPrivateDataInterface(GRASS_PREVIOUS_SRV_GUID, previous_srv.get());
               }
            }
         }
      }
      ID3D11ShaderResourceView* const srv = previous_srv.get();
      native_device_context->VSSetShaderResources(MotionVectorPatches::previous_grass_instances_slot, 1, &srv);
      cmd_list_data.native_state_changes++;
   }

   // The fur strands' and diamonds' geometry shaders get their patched copy ("MotionVectorPatches::PatchGeometryPreviousPosition"): its
   // bytecode now, attached to the game's shader (it goes away with it), the shader at its first patched draw (no device calls in the event)
   static void OnInitPipeline(reshade::api::device* device, reshade::api::pipeline_layout layout, uint32_t subobject_count, const reshade::api::pipeline_subobject* subobjects, reshade::api::pipeline pipeline)
   {
      if (device->get_api() != reshade::api::device_api::d3d11)
         return;
      for (uint32_t i = 0; i < subobject_count; i++)
      {
         if (subobjects[i].type != reshade::api::pipeline_subobject_type::geometry_shader)
            continue;
         const auto* const desc = static_cast<const reshade::api::shader_desc*>(subobjects[i].data);
         const auto* const code = static_cast<const uint8_t*>(desc->code);
         const uint32_t hash = Shader::BinToHash(code, desc->code_size);
         std::string_view source_semantic;
         uint32_t source_index = 0;
         switch (hash)
         {
         case FUR_GEOMETRY_SHADER: // Fur strands: from the fur vertex shaders' clip positions
            source_semantic = "SV_POSITION";
            break;
         case DIAMOND_GEOMETRY_SHADER: // Diamonds: from the world position
            source_semantic = "TEXCOORD";
            source_index = 2;
            break;
         default:
            continue;
         }
         std::string error;
         const std::vector<uint8_t> patched_code = MotionVectorPatches::PatchGeometryPreviousPosition(code, desc->code_size, source_semantic, source_index, &error);
         if (patched_code.empty())
         {
            reshade::log::message(reshade::log::level::warning, std::format("[YLAD MV] GS 0x{:08X} previous position: {}", hash, error).c_str());
            continue;
         }
         reinterpret_cast<ID3D11GeometryShader*>(pipeline.handle)->SetPrivateData(PATCHED_GEOMETRY_CODE_GUID, UINT(patched_code.size()), patched_code.data());
      }
   }

   // Binds the patched or the game's geometry shader for a draw of a fur or diamond vertex shader: the last draw of the context may have
   // left either
   static void DrawWithPreviousGeometry(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, YakuzaLikeADragonDeviceData* game_device_data, bool patch)
   {
      com_ptr<ID3D11GeometryShader> bound;
      native_device_context->GSGetShader(&bound, nullptr, nullptr);
      if (!bound)
         return;
      ID3D11GeometryShader* game_shader = nullptr;
      UINT size = sizeof(game_shader);
      com_ptr<ID3D11GeometryShader> patched;
      if (SUCCEEDED(bound->GetPrivateData(GAME_GEOMETRY_SHADER_GUID, &size, &game_shader)) && game_shader)
      {
         patched = bound;
      }
      else
      {
         game_shader = bound.get();
         size = sizeof(ID3D11GeometryShader*);
         bound->GetPrivateData(PATCHED_GEOMETRY_SHADER_GUID, &size, &patched);
      }
      UINT code_size = 0;
      if (!patched && patch && SUCCEEDED(game_shader->GetPrivateData(PATCHED_GEOMETRY_CODE_GUID, &code_size, nullptr)) && code_size != 0)
      {
         std::vector<uint8_t> code(code_size);
         game_shader->GetPrivateData(PATCHED_GEOMETRY_CODE_GUID, &code_size, code.data());
         if (SUCCEEDED(native_device->CreateGeometryShader(code.data(), code.size(), nullptr, &patched)))
         {
            patched->SetPrivateData(GAME_GEOMETRY_SHADER_GUID, sizeof(game_shader), &game_shader);
            game_shader->SetPrivateDataInterface(PATCHED_GEOMETRY_SHADER_GUID, patched.get());
         }
         else
         {
            reshade::log::message(reshade::log::level::warning, "[YLAD MV] a patched geometry shader's creation failed");
         }
         // Not again
         game_shader->SetPrivateData(PATCHED_GEOMETRY_CODE_GUID, 0, nullptr);
      }
      if (!patched)
         return;
      ID3D11GeometryShader* const shader = (patch ? patched.get() : game_shader);
      if (shader != bound.get())
      {
         native_device_context->GSSetShader(shader, nullptr, 0);
         cmd_list_data.native_state_changes++;
      }
#if DEVELOPMENT
      game_device_data->mv_counters[YakuzaLikeADragonDeviceData::GS_PATCHED_DRAWS] += patch;
#endif
   }

   // The contexts this thread left a motion vector target bound on (the float one in slot 5, the blended one in 6), with its view: the game
   // skips redundant "OMSetRenderTargets", so its next draws would have it too. One deferred context per recording thread, and the
   // immediate one.
   struct BoundMotionVectorTarget
   {
      ID3D11DeviceContext* context;
      ID3D11RenderTargetView* rtv;
      UINT slot;
   };
   static inline thread_local std::vector<BoundMotionVectorTarget> motion_vector_targets_bound;

   static void TrackMotionVectorTarget(ID3D11DeviceContext* native_device_context, ID3D11RenderTargetView* rtv, UINT slot)
   {
      const BoundMotionVectorTarget bound = {.context = native_device_context, .rtv = rtv, .slot = slot};
      if (const auto it = std::ranges::find(motion_vector_targets_bound, native_device_context, &BoundMotionVectorTarget::context); it != motion_vector_targets_bound.end())
      {
         *it = bound;
      }
      else
      {
         motion_vector_targets_bound.push_back(bound);
      }
   }

   // Puts the game's targets back (those before the slot) where this thread left a motion vector target bound, before a draw that doesn't
   // write it
   static void UnbindMotionVectorTarget(ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data)
   {
      const auto it = std::ranges::find(motion_vector_targets_bound, native_device_context, &BoundMotionVectorTarget::context);
      if (it == motion_vector_targets_bound.end())
         return;
      const BoundMotionVectorTarget bound = *it;
      motion_vector_targets_bound.erase(it);
      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(bound.slot + 1, &rtvs[0], &dsv);
      // Else the game bound its targets since
      if (rtvs[bound.slot].get() != bound.rtv)
         return;
      ID3D11RenderTargetView* game_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      for (UINT i = 0; i < bound.slot; i++)
      {
         game_rtvs[i] = rtvs[i].get();
      }
      native_device_context->OMSetRenderTargets(bound.slot, game_rtvs, dsv.get());
      cmd_list_data.native_state_changes++;
   }

   // For a draw of a patchable shader that draws unpatched: the last draw of the context may have left the patched one and our target
   static void DrawGameShader(ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data)
   {
      UnbindMotionVectorTarget(native_device_context, cmd_list_data);
      native_device_context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(cmd_list_data.pipeline_state_original_pixel_shader.handle), nullptr, 0);
      cmd_list_data.native_state_changes++;
   }

   // The game bound targets besides the scene (RT0): ours from the last draw can be left in "target"
   static bool HasOtherTargets(const com_ptr<ID3D11RenderTargetView>* rtvs, UINT target, const ID3D11RenderTargetView* ours)
   {
      return std::any_of(&rtvs[1], &rtvs[target], [](const com_ptr<ID3D11RenderTargetView>& rtv)
                { return rtv != nullptr; }) ||
             (rtvs[target] && rtvs[target].get() != ours);
   }

   // The patched copy of a game pixel shader, made by the first draw that needs it: "patch_code" returns its bytecode, or empty with the
   // reason. Two threads may patch the same shader: the first one stays. The map's elements keep their addresses.
   template <typename Key, typename PatchCode>
   static YakuzaLikeADragonDeviceData::PatchedPixelShader& GetPatchedPixelShader(ID3D11Device* native_device, std::shared_mutex* mutex, std::unordered_map<Key, YakuzaLikeADragonDeviceData::PatchedPixelShader>* shaders, Key key, const PatchCode& patch_code)
   {
      {
         const std::shared_lock lock(*mutex);
         if (const auto it = shaders->find(key); it != shaders->end())
            return it->second;
      }
      std::string error = "no bytecode";
      const std::vector<uint8_t> code = patch_code(&error);
      com_ptr<ID3D11PixelShader> shader;
      if (!code.empty() && FAILED(native_device->CreatePixelShader(code.data(), code.size(), nullptr, &shader)))
      {
         error = "creation failed";
         reshade::log::message(reshade::log::level::warning, std::format("[YLAD MV] patched PS {:#x}: {}", uint64_t(key), error).c_str());
      }
      const std::unique_lock lock(*mutex);
      const auto [it, added] = shaders->try_emplace(key);
      if (added)
      {
         it->second.shader = std::move(shader);
         it->second.refusal = std::move(error);
      }
      return it->second;
   }

   // The G-buffer shaders that pack motion vectors into g_buffer4 (slot 4) draw with their patched copy, which also writes them as floats
   // to slot 5 ("MotionVectorPatches::PatchFloatMotionVectors"). Every draw of a patchable shader binds the patched or the game's one: the
   // last draw of the context may have left either. The blend states give slot 5 slot 4's blend and write mask ("OnCreateBlendState").
   static void DrawWithFloatMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t pixel_shader_hash)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      auto* const pixel_shader = &GetPatchedPixelShader(native_device, &game_device_data.float_motion_vector_shaders_mutex, &game_device_data.float_motion_vector_shaders, pixel_shader_hash, [&](std::string* error)
         {
            const std::vector<uint8_t> code = ReadShaderCode(device_data, cmd_list_data.pipeline_state_original_pixel_shader);
            return (code.empty() ? code : MotionVectorPatches::PatchFloatMotionVectors(code.data(), code.size(), error)); });

      const bool active = game_device_data.float_motion_vectors_active;
      if (!pixel_shader->shader)
      {
#if DEVELOPMENT
         // Only g_buffer4's own writers matter (the fullscreen 0xB80B3E37 and the depth based 0xEBD8F3AB in the trace)
         com_ptr<ID3D11RenderTargetView> rtvs[5];
         if (active)
         {
            native_device_context->OMGetRenderTargets(5, &rtvs[0], nullptr);
         }
         com_ptr<ID3D11Resource> target;
         if (rtvs[4])
         {
            rtvs[4]->GetResource(&target);
         }
         bool writes_g_buffer4 = false;
         if (target)
         {
            const std::shared_lock lock(game_device_data.sr_resources_mutex);
            writes_g_buffer4 = target == game_device_data.float_motion_vectors_source;
         }
         if (writes_g_buffer4)
         {
            game_device_data.mv_counters[YakuzaLikeADragonDeviceData::FLOAT_REFUSED]++;
            Mcp::Annotate(cmd_list_data, "float_mv_refused");
            if (!pixel_shader->refusal_logged.exchange(true))
            {
               reshade::log::message(reshade::log::level::info, std::format("[YLAD MV] PS 0x{:08X} writes g_buffer4 without float motion vectors: {}", pixel_shader_hash, pixel_shader->refusal).c_str());
            }
         }
#endif
         UnbindMotionVectorTarget(native_device_context, cmd_list_data);
         return;
      }

      com_ptr<ID3D11RenderTargetView> rtvs[5];
      com_ptr<ID3D11DepthStencilView> dsv;
      com_ptr<ID3D11RenderTargetView> float_rtv;
      // g_buffer4 is also where the blended target and the draws mask are cleared
      if (active || game_device_data.blended_motion_vectors_active || game_device_data.reactive_active)
      {
         native_device_context->OMGetRenderTargets(5, &rtvs[0], &dsv);
      }
      // Not in the depth prepass (no targets). Any target 4 of these shaders is g_buffer4, taken if it fits ours (none with MSAA).
      if (rtvs[4])
      {
         com_ptr<ID3D11Resource> target;
         rtvs[4]->GetResource(&target);
         {
            const std::shared_lock lock(game_device_data.sr_resources_mutex);
            if (target == game_device_data.float_motion_vectors_source)
            {
               float_rtv = game_device_data.sr_float_motion_vectors.rtv;
            }
         }
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
         rtvs[4]->GetDesc(&rtv_desc);
         if (!float_rtv && rtv_desc.Format == DXGI_FORMAT_R11G11B10_FLOAT && rtv_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D)
         {
            const std::unique_lock lock(game_device_data.sr_resources_mutex);
            if (const auto& views = game_device_data.sr_float_motion_vectors; views.srv && GetViewTextureSize(views.srv.get()) == GetViewTextureSize(rtvs[4].get()))
            {
               game_device_data.float_motion_vectors_source = target;
               float_rtv = views.rtv;
            }
         }
      }
      if (!float_rtv || !active)
      {
         DrawGameShader(native_device_context, cmd_list_data);
         return;
      }

      ID3D11RenderTargetView* const targets[] = {rtvs[0].get(), rtvs[1].get(), rtvs[2].get(), rtvs[3].get(), rtvs[4].get(), float_rtv.get()};
      native_device_context->OMSetRenderTargets(6, targets, dsv.get());
      native_device_context->PSSetShader(pixel_shader->shader.get(), nullptr, 0);
      cmd_list_data.native_state_changes++;
      TrackMotionVectorTarget(native_device_context, float_rtv.get(), MotionVectorPatches::float_motion_vector_target);
#if DEVELOPMENT
      game_device_data.mv_counters[YakuzaLikeADragonDeviceData::FLOAT_DRAWS]++;
      Mcp::Annotate(cmd_list_data, "float_mv");
#endif
   }

   // The draws without motion vectors in the G-buffer that draw into the scene the upscaler reads (glass, sky, unlit, the sea) draw with
   // their patched copy, which also writes slot 6 ("MotionVectorPatches::PatchBlendedMotionVectors"), patched with the bound vertex
   // shader's clip positions. The decode composites it over the opaque motion. Only with the scene alone in RT0, slots 1-5 stay empty.
   // Every draw of a listed shader binds the patched or the game's one: the last draw of the context may have left either.
   static void DrawWithBlendedMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t pixel_shader_hash, bool sea, uint32_t vertex_shader_hash, PreviousPositions::Bound vertex_shader_bound)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // The added clip positions are only in the patched vertex shader
      const bool added_positions = !sea && GetAddedPreviousPosition(vertex_shader_hash) == MotionVectorPatches::AddedPreviousPosition::CLIP;
      if (!game_device_data.blended_motion_vectors_active || (!sea && vertex_shader_hash == 0) || (added_positions && vertex_shader_bound != PreviousPositions::Bound::PATCHED))
      {
         DrawGameShader(native_device_context, cmd_list_data);
         return;
      }

      constexpr UINT target = MotionVectorPatches::blended_motion_vector_target;
      com_ptr<ID3D11RenderTargetView> rtvs[target + 1];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(target + 1, &rtvs[0], &dsv);
      TextureViews blended_motion_vectors;
      bool scene = false;
      if (rtvs[0])
      {
         com_ptr<ID3D11Resource> color;
         rtvs[0]->GetResource(&color);
         const std::shared_lock lock(game_device_data.sr_resources_mutex);
         scene = color == game_device_data.scene_color;
         blended_motion_vectors = game_device_data.sr_blended_motion_vectors;
      }
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
      if (scene)
      {
         rtvs[0]->GetDesc(&rtv_desc);
      }
      // Not MSAA (no target then), nor an offscreen pass (the sea's simulation)
      if (!scene || !blended_motion_vectors.rtv || rtv_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || GetViewTextureSize(blended_motion_vectors.srv.get()) != GetViewTextureSize(rtvs[0].get()))
      {
         DrawGameShader(native_device_context, cmd_list_data);
         return;
      }

      const uint64_t key = (uint64_t(pixel_shader_hash) << 32) | (sea ? 0 : vertex_shader_hash);
      auto* const pixel_shader = &GetPatchedPixelShader(native_device, &game_device_data.blended_motion_vector_shaders_mutex, &game_device_data.blended_motion_vector_shaders, key, [&](std::string* error)
         {
            const std::vector<uint8_t> code = ReadShaderCode(device_data, cmd_list_data.pipeline_state_original_pixel_shader);
            std::vector<uint8_t> vertex_code;
            if (!sea)
            {
               vertex_code = ReadShaderCode(device_data, cmd_list_data.pipeline_state_original_vertex_shader);
            }
            if (added_positions && !vertex_code.empty())
            {
               vertex_code = MotionVectorPatches::PatchPreviousPosition(vertex_code.data(), vertex_code.size(), error, MotionVectorPatches::AddedPreviousPosition::CLIP).code;
            }
            if (code.empty() || (!sea && vertex_code.empty()))
               return std::vector<uint8_t>();
            return MotionVectorPatches::PatchBlendedMotionVectors(code.data(), code.size(), sea ? nullptr : vertex_code.data(), vertex_code.size(), error); });

      // The game's other targets would be dropped
      if (!pixel_shader->shader || HasOtherTargets(rtvs, target, blended_motion_vectors.rtv.get()))
      {
#if DEVELOPMENT
         game_device_data.mv_counters[YakuzaLikeADragonDeviceData::BLENDED_REFUSED]++;
         Mcp::Annotate(cmd_list_data, pixel_shader->shader ? "blended_mv_other_targets" : "blended_mv_refused");
#endif
         if (!pixel_shader->shader && !pixel_shader->refusal_logged.exchange(true))
         {
            reshade::log::message(reshade::log::level::info, std::format("[YLAD MV] PS 0x{:08X} with VS 0x{:08X} draws into the scene without blended motion vectors: {}", pixel_shader_hash, sea ? 0 : vertex_shader_hash, pixel_shader->refusal).c_str());
         }
         DrawGameShader(native_device_context, cmd_list_data);
         return;
      }

      ID3D11RenderTargetView* const targets[target + 1] = {rtvs[0].get(), nullptr, nullptr, nullptr, nullptr, nullptr, blended_motion_vectors.rtv.get()};
      native_device_context->OMSetRenderTargets(target + 1, targets, dsv.get());
      native_device_context->PSSetShader(pixel_shader->shader.get(), nullptr, 0);
      cmd_list_data.native_state_changes++;
      TrackMotionVectorTarget(native_device_context, blended_motion_vectors.rtv.get(), target);
#if DEVELOPMENT
      game_device_data.mv_counters[YakuzaLikeADragonDeviceData::BLENDED_DRAWS]++;
      Mcp::Annotate(cmd_list_data, sea ? "blended_mv_sea" : "blended_mv");
#endif
   }

   // A blended draw into the scene the upscaler reads, without motion vectors of its own (particles, glows: not "BLENDED_PIXEL_SHADERS"),
   // draws with its patched copy, which also writes the masks into slot 7 ("MotionVectorPatch::PatchPixelShaderReactive", max blended).
   // ALPHA (SRC_ALPHA / INV_SRC_ALPHA: reactivity and transparency & composition), ADDITIVE (SRC_ALPHA / ONE), ADDITIVE_ONE (ONE / ONE:
   // reactivity from the color), PREMULTIPLIED (ONE / INV_SRC_ALPHA: both, reactivity from the color too); any other blend writes none. The
   // camera jitters the draw, so the mask is jittered like the color (FMSK-3). False (nothing bound) for any other draw.
   static bool DrawWithReactiveMask(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t pixel_shader_hash)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (!game_device_data.reactive_active)
         return false;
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

      constexpr UINT target = MotionVectorPatches::reactive_target;
      com_ptr<ID3D11RenderTargetView> rtvs[target + 1];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(target + 1, &rtvs[0], &dsv);
      if (!rtvs[0])
         return false;
      // A blended draw that writes depth (the menu's city backdrop cards) gets the camera's motion from the decode, as in the game's TAA: a mask
      // would only throw away the history of a static image
      if (dsv)
      {
         com_ptr<ID3D11DepthStencilState> depth_stencil_state;
         native_device_context->OMGetDepthStencilState(&depth_stencil_state, nullptr);
         // No state bound = D3D11's default: depth test and write on
         D3D11_DEPTH_STENCIL_DESC depth_desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
         if (depth_stencil_state)
         {
            depth_stencil_state->GetDesc(&depth_desc);
         }
         if (depth_desc.DepthEnable && depth_desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL)
         {
#if DEVELOPMENT
            Mcp::Annotate(cmd_list_data, "reactive_depth_write");
#endif
            return false;
         }
      }
      com_ptr<ID3D11RenderTargetView> mask_rtv;
      {
         com_ptr<ID3D11Resource> color;
         rtvs[0]->GetResource(&color);
         const std::shared_lock lock(game_device_data.sr_resources_mutex);
         if (color != game_device_data.scene_color)
            return false;
         mask_rtv = game_device_data.sr_draws_mask.rtv;
      }
      // The scene alone, not MSAA (no mask then)
      D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
      rtvs[0]->GetDesc(&rtv_desc);
      if (!mask_rtv || HasOtherTargets(rtvs, target, mask_rtv.get()) || rtv_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || GetViewTextureSize(rtvs[0].get()) != GetViewTextureSize(mask_rtv.get()))
         return false;

      auto& pixel_shader = GetPatchedPixelShader(native_device, &game_device_data.reactive_shaders_mutex, &game_device_data.reactive_pixel_shaders[size_t(mode)], pixel_shader_hash, [&](std::string* error)
         {
            // The reactive patch only reads the target slot (the game's targets are below it) and the inputs (below the position's)
            constexpr MotionVectorPatch::Layout layout = {.object_slot = 0, .current_position_register = 32, .previous_position_register = 32, .target_slot = target};
            const std::vector<uint8_t> code = ReadShaderCode(device_data, cmd_list_data.pipeline_state_original_pixel_shader);
            return (code.empty() ? code : MotionVectorPatch::PatchPixelShaderReactive(code.data(), code.size(), layout, target, mode, error)); });
      if (!pixel_shader.shader)
      {
         if (!pixel_shader.refusal_logged.exchange(true))
         {
            reshade::log::message(reshade::log::level::info, std::format("[YLAD Reactive] PS 0x{:08X} mode {} draws into the scene without the masks: {}", pixel_shader_hash, int(mode), pixel_shader.refusal).c_str());
         }
         return false;
      }

      ID3D11RenderTargetView* targets[target + 1] = {rtvs[0].get()};
      targets[target] = mask_rtv.get();
      native_device_context->OMSetRenderTargets(target + 1, targets, dsv.get());
      native_device_context->PSSetShader(pixel_shader.shader.get(), nullptr, 0);
      cmd_list_data.native_state_changes++;
      TrackMotionVectorTarget(native_device_context, mask_rtv.get(), target);
#if DEVELOPMENT
      game_device_data.mv_counters[YakuzaLikeADragonDeviceData::REACTIVE_DRAWS]++;
      Mcp::Annotate(cmd_list_data, "reactive_mode", int(mode));
#endif
      return true;
   }

   // The game's per frame post process update (0x141F08BD0): it advances its TAA's jitter sample and writes it into the camera. Everything
   // that needs the sample later in the frame reads it from the same tables again.
   using UpdatePostProcess = void* (*)(void* post_process);
   using JitterSample = std::array<float, 4>; // 0 to 1 in xy, +y down
   static inline MinHook::HookedFunction<UpdatePostProcess> update_post_process;
   static inline std::span<JitterSample> jitter_samples; // The 4 samples without MSAA, then the 6 with it
   static inline std::array<JitterSample, 10> vanilla_jitter_samples;
   static inline bool jitter_replaced = false;
   // The upscaler's sample ("GetSRJitter"), taken at present; none for the game's samples
   struct JitterOverride
   {
      std::shared_mutex mutex;
      std::optional<std::array<float, 2>> sample;
   };
   static inline JitterOverride jitter_override;

   // The game holds each of its 4 samples for two frames; an upscaler needs more of them, and a new one every frame
   static void* UpdatePostProcessDetour(void* post_process)
   {
      std::optional<std::array<float, 2>> sample;
      {
         const std::shared_lock lock(jitter_override.mutex);
         sample = jitter_override.sample;
      }
      if (sample)
      {
         std::ranges::fill(jitter_samples, JitterSample{(*sample)[0] + 0.5f, (*sample)[1] + 0.5f, 0.f, 0.f});
         jitter_replaced = true;
      }
      else if (std::exchange(jitter_replaced, false))
      {
         std::ranges::copy(vanilla_jitter_samples, jitter_samples.begin());
      }
      return update_post_process.original(post_process);
   }

   static void HookJitter()
   {
      if (update_post_process.target)
         return;
      auto* const base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
      const auto* const nt_headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
      // mov rax, rsp; push r12; push r14; push r15; sub rsp, 0xE0
      constexpr std::array<uint8_t, 16> prologue = {0x48, 0x8B, 0xC4, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xE0, 0x00, 0x00, 0x00};
      uint8_t* const target = base + 0x1F08BD0;
      if (nt_headers->FileHeader.TimeDateStamp != 0x6141B906 || std::memcmp(target, prologue.data(), prologue.size()) != 0)
      {
         // The upscaler then runs with the game's samples
         reshade::log::message(reshade::log::level::warning, "[YLAD SR] unknown game version, the jitter stays the game's");
         return;
      }
      jitter_samples = {reinterpret_cast<JitterSample*>(base + 0x3FEF2C0), vanilla_jitter_samples.size()};
      std::ranges::copy(jitter_samples, vanilla_jitter_samples.begin());
      if (!MinHook::Attach(&update_post_process, target, &UpdatePostProcessDetour))
      {
         reshade::log::message(reshade::log::level::warning, "[YLAD SR] the jitter hook failed");
      }
   }

   // The depth of the draws that write the motion vectors (the 5th G-buffer target)
   static void FindSceneDepth(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, YakuzaLikeADragonDeviceData* game_device_data)
   {
      com_ptr<ID3D11RenderTargetView> rtvs[5];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(5, &rtvs[0], &dsv);
      if (!rtvs[4] || !dsv)
         return;
      game_device_data->scene_depth_found = true;
      com_ptr<ID3D11Resource> depth;
      dsv->GetResource(&depth);
      const std::unique_lock lock(game_device_data->sr_resources_mutex);
      if (game_device_data->scene_depth == depth)
         return;
      game_device_data->scene_depth = depth;
      game_device_data->scene_depth_srv.reset();
      D3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc;
      dsv->GetDesc(&dsv_desc);
      const D3D11_SRV_DIMENSION dimension = (dsv_desc.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DMS ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D);
      const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(dimension, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, 0, 1);
      native_device->CreateShaderResourceView(depth.get(), &srv_desc, &game_device_data->scene_depth_srv);
   }

#if DEVELOPMENT
   // Up to 20 lines a second: an event can repeat every frame
   static void LogSRTrap(YakuzaLikeADragonDeviceData* game_device_data, const std::string& message)
   {
      {
         const std::unique_lock lock(game_device_data->sr_trap_log_mutex);
         const uint64_t second = GetTickCount64() / 1000;
         if (second != game_device_data->sr_trap_log_second)
         {
            game_device_data->sr_trap_log_second = second;
            game_device_data->sr_trap_log_lines = 0;
         }
         if (++game_device_data->sr_trap_log_lines > 20)
            return;
      }
      reshade::log::message(reshade::log::level::info, message.c_str());
   }

   static void LogSREvent(DeviceData& device_data, bool game_reset, bool output_recreated, bool drawn, uint32_t refusals, uint2 size)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.sr_events++;
      game_device_data.sr_frames_to_follow = 30;
      LogSRTrap(&game_device_data, std::format("[YLAD SR] frame {}: reset game {} forced {} output_recreated {}, drawn {}, refused {:#x}, size {}x{}, sr type {}", game_device_data.frame.load(), int(game_reset), int(device_data.force_reset_sr.load()), int(output_recreated), int(drawn), refusals, size.x, size.y, int(device_data.sr_type)));
   }

   // Copies the centres of a 4x4 grid of the upscaler's source and output, and compares the medians of max(r,g,b) of the copies of 3 executions ago (a median: one firefly on a sample isn't a dark frame)
   static void ProbeDarkOutput(ID3D11DeviceContext* native_device_context, YakuzaLikeADragonDeviceData* game_device_data, ID3D11Resource* source, ID3D11Resource* output)
   {
      auto& probe = game_device_data->dark_output_probe;
      const uint32_t slot = probe.next;
      probe.next = (slot + 1) % 3;

      // Median of max(r,g,b), or none if the copy isn't ready yet
      const auto read_median = [&](ID3D11Texture2D* staging) -> std::optional<float>
      {
         D3D11_TEXTURE2D_DESC desc;
         staging->GetDesc(&desc);
         if (desc.Format != DXGI_FORMAT_R11G11B10_FLOAT && desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT)
         {
            if (!std::exchange(probe.unsupported_format_logged, true))
            {
               reshade::log::message(reshade::log::level::info, std::format("[YLAD SR] dark output check skipped: format {}", int(desc.Format)).c_str());
            }
            return std::nullopt;
         }
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (FAILED(native_device_context->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
            return std::nullopt;
         std::array<float, 16> values;
         for (UINT i = 0; i < desc.Width; i++)
         {
            DirectX::XMFLOAT3 rgb;
            if (desc.Format == DXGI_FORMAT_R11G11B10_FLOAT)
            {
               const DirectX::PackedVector::XMFLOAT3PK packed(static_cast<const uint32_t*>(mapped.pData)[i]);
               DirectX::XMStoreFloat3(&rgb, DirectX::PackedVector::XMLoadFloat3PK(&packed));
            }
            else
            {
               const auto* const half = static_cast<const DirectX::PackedVector::HALF*>(mapped.pData) + i * 4;
               rgb = {DirectX::PackedVector::XMConvertHalfToFloat(half[0]), DirectX::PackedVector::XMConvertHalfToFloat(half[1]), DirectX::PackedVector::XMConvertHalfToFloat(half[2])};
            }
            values[i] = (std::max)({rgb.x, rgb.y, rgb.z});
         }
         native_device_context->Unmap(staging, 0);
         std::nth_element(values.begin(), values.begin() + 8, values.end());
         return values[8];
      };
      if (probe.frames[slot])
      {
         const std::optional<float> source_median = read_median(probe.source[slot].get());
         const std::optional<float> output_median = (source_median ? read_median(probe.output[slot].get()) : std::nullopt);
         if (output_median)
         {
            const bool dark = *source_median > 0.02f && *output_median < 0.25f * *source_median;
            const bool follow = game_device_data->sr_frames_to_follow > 0;
            if (follow)
            {
               game_device_data->sr_frames_to_follow--;
            }
            if (dark)
            {
               game_device_data->sr_dark_frames++;
               LogSRTrap(game_device_data, std::format("[YLAD SR] dark output: frame {} (recorded), source median {}, output median {}", *probe.frames[slot], *source_median, *output_median));
            }
            else if (follow)
            {
               LogSRTrap(game_device_data, std::format("[YLAD SR] frame {} (recorded): source median {}, output median {}", *probe.frames[slot], *source_median, *output_median));
            }
         }
      }

      probe.frames[slot].reset();
      const auto copy_texels = [&](ID3D11Resource* resource, com_ptr<ID3D11Texture2D>* staging)
      {
         com_ptr<ID3D11Texture2D> texture;
         if (!resource || FAILED(resource->QueryInterface(&texture)))
            return false;
         D3D11_TEXTURE2D_DESC desc;
         texture->GetDesc(&desc);
         if (desc.SampleDesc.Count != 1)
            return false;
         D3D11_TEXTURE2D_DESC staging_desc = {};
         if (*staging)
         {
            (*staging)->GetDesc(&staging_desc);
         }
         if (staging_desc.Format != desc.Format)
         {
            staging->reset();
            const CD3D11_TEXTURE2D_DESC new_desc(desc.Format, 16, 1, 1, 1, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
            com_ptr<ID3D11Device> native_device;
            native_device_context->GetDevice(&native_device);
            if (FAILED(native_device->CreateTexture2D(&new_desc, nullptr, &*staging)))
               return false;
         }
         for (UINT i = 0; i < 16; i++)
         {
            const UINT x = (i % 4 * 2 + 1) * desc.Width / 8;
            const UINT y = (i / 4 * 2 + 1) * desc.Height / 8;
            const D3D11_BOX box = {x, y, 0, x + 1, y + 1, 1};
            native_device_context->CopySubresourceRegion(staging->get(), 0, i, 0, 0, texture.get(), 0, &box);
         }
         return true;
      };
      // "com_ptr" overloads "&"
      if (copy_texels(source, std::addressof(probe.source[slot])) && copy_texels(output, std::addressof(probe.output[slot])))
      {
         probe.frames[slot] = game_device_data->frame;
      }
   }
#endif

   // At "ps_taa_adjust": takes the scene before it, and its jitter. False if the upscaler can't run this frame: the game's TAA then does.
   static bool StartSuperResolution(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.split_context = 0;
      game_device_data.split = {};
      if (!game_device_data.sr_active)
         return false;

      YakuzaLikeADragonDeviceData::SRSplit split;
      com_ptr<ID3D11Buffer> constants;
      native_device_context->PSGetShaderResources(0, 1, &split.color_srv);
      native_device_context->PSGetConstantBuffers(PASS_CB_SLOT, 1, &constants);
      // Null the first time a buffer is seen
      const auto jitter = PreviousPositions::GetUpload(constants.get(), sizeof(split.jitter));
      if (jitter)
      {
         std::memcpy(split.jitter.data(), jitter->data(), sizeof(split.jitter));
      }

      D3D11_TEXTURE2D_DESC color_desc = {};
      com_ptr<ID3D11Resource> color;
      if (split.color_srv)
      {
         split.color_srv->GetResource(&color);
         if (com_ptr<ID3D11Texture2D> color_texture; SUCCEEDED(color->QueryInterface(&color_texture)))
         {
            color_texture->GetDesc(&color_desc);
         }
      }
      split.size = {color_desc.Width, color_desc.Height};

      bool textures_ready = false;
      uint2 depth_size = {};
      if (color_desc.SampleDesc.Count != 1)
      {
         const std::unique_lock lock(game_device_data.sr_resources_mutex);
         game_device_data.scene_color.reset();
      }
      else
      {
         const std::unique_lock lock(game_device_data.sr_resources_mutex);
         game_device_data.scene_color = std::move(color);
         if (game_device_data.scene_depth_srv)
         {
            depth_size = GetViewTextureSize(game_device_data.scene_depth_srv.get());
         }
         // A new float or blended target (its address can be the old one's) is neither cleared nor bound by the draws yet
         if (GetViewTextureSize(game_device_data.sr_float_motion_vectors.srv.get()) != split.size)
         {
            game_device_data.float_motion_vectors_source.reset();
            const std::unique_lock clears_lock(game_device_data.target_clears.mutex);
            game_device_data.target_clears.float_motion_vectors = {};
            game_device_data.target_clears.blended_motion_vectors = {};
         }
         constexpr UINT compute_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
         textures_ready = EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R16G16B16A16_FLOAT, compute_flags | D3D11_BIND_RENDER_TARGET, &game_device_data.sr_output) &&
                          EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R16G16_FLOAT, compute_flags, &game_device_data.sr_motion_vectors) &&
                          EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R32_FLOAT, compute_flags, &game_device_data.sr_device_depth) &&
                          EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R16G16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data.sr_float_motion_vectors) &&
                          EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data.sr_blended_motion_vectors);
         split.depth_srv = game_device_data.scene_depth_srv;
         split.output = game_device_data.sr_output;
         split.motion_vectors = game_device_data.sr_motion_vectors;
         split.device_depth = game_device_data.sr_device_depth;
         split.float_motion_vectors = game_device_data.sr_float_motion_vectors;
         split.blended_motion_vectors = game_device_data.sr_blended_motion_vectors;

         // Optional: without them the upscaler runs without masks
         bool masks_ready = game_device_data.reactive_active && textures_ready;
         if (masks_ready && !game_device_data.sr_reactive_constants)
         {
            constexpr D3D11_BUFFER_DESC desc = {.ByteWidth = sizeof(float) * 4, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
            native_device->CreateBuffer(&desc, nullptr, &game_device_data.sr_reactive_constants);
         }
         masks_ready = masks_ready && game_device_data.sr_reactive_constants &&
                       EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R8G8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &game_device_data.sr_draws_mask) &&
                       EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R8_UNORM, compute_flags, &game_device_data.sr_reactive_mask) &&
                       EnsureTextureViews(native_device, split.size, DXGI_FORMAT_R8_UNORM, compute_flags, &game_device_data.sr_transparency_mask);
         if (masks_ready)
         {
            split.draws_mask = game_device_data.sr_draws_mask;
            split.reactive_mask = game_device_data.sr_reactive_mask;
            split.transparency_mask = game_device_data.sr_transparency_mask;
         }
         else
         {
            game_device_data.sr_draws_mask = {};
            game_device_data.sr_reactive_mask = {};
            game_device_data.sr_transparency_mask = {};
            const std::unique_lock clears_lock(game_device_data.target_clears.mutex);
            game_device_data.target_clears.draws_mask = {};
         }
      }
      bool shaders_ready = false;
      {
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         shaders_ready = HasShaders(device_data.native_compute_shaders, "YLAD Motion Vector Decode CS"_h, "YLAD Motion Vector Decode MS CS"_h) && PrepareRCAS(native_device, device_data);
      }

      // Every fullscreen pass of the context appends its quad to the same ring (0x1403CDC40)
      UINT stride = 0;
      UINT offset = 0;
      native_device_context->IAGetVertexBuffers(0, 1, &split.quads, &stride, &offset);
      D3D11_BUFFER_DESC quads_desc = {};
      if (split.quads)
      {
         split.quads->GetDesc(&quads_desc);
      }

      const uint32_t refusals = (native_device_context->GetType() == D3D11_DEVICE_CONTEXT_DEFERRED ? 0 : SR_REFUSAL_IMMEDIATE_CONTEXT) | (jitter ? 0 : SR_REFUSAL_NO_CONSTANTS) |
                                (textures_ready ? 0 : SR_REFUSAL_TEXTURES) | (depth_size == split.size ? 0 : SR_REFUSAL_DEPTH) | (shaders_ready ? 0 : SR_REFUSAL_SHADERS) |
                                (split.quads && quads_desc.Usage == D3D11_USAGE_DYNAMIC ? 0 : SR_REFUSAL_VERTEX_BUFFER);
      if (refusals != 0)
      {
#if DEVELOPMENT
         game_device_data.sr_no_constants += (jitter ? 0 : 1);
         game_device_data.sr_refusals.fetch_or(refusals);
         LogSREvent(device_data, false, false, false, refusals, split.size);
#endif
         if ((refusals & ~game_device_data.sr_refusals_logged.fetch_or(refusals)) != 0)
         {
            reshade::log::message(reshade::log::level::info, std::format("[YLAD SR] a frame keeps the game's TAA, reasons {:#x} (1 immediate context, 2 constants not seen yet, 4 scene or textures, 8 depth, 16 shaders loading, 32 vertex buffer): scene {}x{}, {} samples, depth {}x{}", refusals, color_desc.Width, color_desc.Height, color_desc.SampleDesc.Count, depth_size.x, depth_size.y).c_str());
         }
         return false;
      }
      game_device_data.split = std::move(split);
      game_device_data.split_context = reinterpret_cast<uint64_t>(native_device_context);
      return true;
   }

   // At "ps_taa", in its place: decodes the motion vectors, then ends the first part of the command list
   static void SplitForSuperResolution(ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      auto& split = game_device_data.split;
      // As a render target, its view would be unbound from the decode
      UnbindMotionVectorTarget(native_device_context, cmd_list_data);
      // The decode must never read older frames' values: without the game's clear of g_buffer4 in this frame or the last (first frame, a new
      // target, the toggle or the upscaler just turned on), it reads the marker only
      const uint32_t frame = game_device_data.frame;
      YakuzaLikeADragonDeviceData::TargetClear float_clear, blended_clear, draws_mask_clear;
      {
         const std::shared_lock lock(game_device_data.target_clears.mutex);
         float_clear = game_device_data.target_clears.float_motion_vectors;
         blended_clear = game_device_data.target_clears.blended_motion_vectors;
         draws_mask_clear = game_device_data.target_clears.draws_mask;
      }
      if (!float_clear.IsFresh(split.float_motion_vectors.texture.get(), frame))
      {
         native_device_context->ClearRenderTargetView(split.float_motion_vectors.rtv.get(), FLOAT_MOTION_VECTORS_CLEAR);
#if DEVELOPMENT
         game_device_data.mv_counters[YakuzaLikeADragonDeviceData::FLOAT_SPLIT_CLEARED]++;
#endif
      }
      if (!blended_clear.IsFresh(split.blended_motion_vectors.texture.get(), frame))
      {
         native_device_context->ClearRenderTargetView(split.blended_motion_vectors.rtv.get(), BLENDED_MOTION_VECTORS_CLEAR);
      }
      if (split.draws_mask.rtv && !draws_mask_clear.IsFresh(split.draws_mask.texture.get(), frame))
      {
         native_device_context->ClearRenderTargetView(split.draws_mask.rtv.get(), DRAWS_MASK_CLEAR);
      }
      com_ptr<ID3D11ShaderResourceView> packed_motion_vectors;
      com_ptr<ID3D11Buffer> constants;
      com_ptr<ID3D11Buffer> camera;
      native_device_context->PSGetShaderResources(5, 1, &packed_motion_vectors);
      native_device_context->PSGetConstantBuffers(PASS_CB_SLOT, 1, &constants);
      native_device_context->PSGetConstantBuffers(CAMERA_CB_SLOT, 1, &camera);

      // The game restarts its own history
      if (const auto upload = PreviousPositions::GetUpload(constants.get(), sizeof(float) * 4))
      {
         float values[4];
         std::memcpy(values, upload->data(), sizeof(values));
         split.reset = values[2] != 0.f;
      }
      // The projection's rows, reversed Z
      if (const auto upload = PreviousPositions::GetUpload(camera.get(), sizeof(float) * 16))
      {
         float projection[4][4];
         std::memcpy(projection, upload->data(), sizeof(projection));
         if (projection[1][1] > 0.f && projection[2][2] > 0.f && projection[2][3] > 0.f)
         {
            split.vertical_fov = 2.f * std::atan(1.f / projection[1][1]);
            split.near_plane = projection[2][3] / (1.f + projection[2][2]);
            split.far_plane = projection[2][3] / projection[2][2];
         }
      }

      {
         D3D11_SHADER_RESOURCE_VIEW_DESC depth_desc;
         split.depth_srv->GetDesc(&depth_desc);
         const uint32_t shader = (depth_desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMS ? "YLAD Motion Vector Decode MS CS"_h : "YLAD Motion Vector Decode CS"_h);
         // Without the masks their views are null: the decode reads 0 and its writes are dropped
         ID3D11ShaderResourceView* const srvs[] = {packed_motion_vectors.get(), split.depth_srv.get(), split.float_motion_vectors.srv.get(), split.blended_motion_vectors.srv.get(), split.draws_mask.srv.get()};
         ID3D11UnorderedAccessView* const uavs[] = {split.motion_vectors.uav.get(), split.device_depth.uav.get(), split.reactive_mask.uav.get(), split.transparency_mask.uav.get()};
         ID3D11Buffer* const camera_buffer = camera.get();
         com_ptr<ID3D11Buffer> reactive_constants;
         if (split.draws_mask.srv)
         {
            const std::shared_lock lock(game_device_data.sr_resources_mutex);
            reactive_constants = game_device_data.sr_reactive_constants;
         }
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         if (reactive_constants)
         {
            const float values[4] = {g_sr_reactive_scale, g_sr_reactive_threshold};
            native_device_context->UpdateSubresource(reactive_constants.get(), 0, nullptr, values, 0, 0);
            ID3D11Buffer* const buffer = reactive_constants.get();
            native_device_context->CSSetConstantBuffers(0, 1, &buffer);
         }
         native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
         native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
         native_device_context->CSSetConstantBuffers(CAMERA_CB_SLOT, 1, &camera_buffer);
         native_device_context->CSSetShader(FindShader(device_data.native_compute_shaders, shader), nullptr, 0);
         native_device_context->Dispatch((split.size.x + 7) / 8, (split.size.y + 7) / 8, 1);
         compute_state.Restore(native_device_context);
      }
#if DEVELOPMENT
      QueueInjectedPassTrace(native_device_context, "Luma Motion Vector Decode", split.motion_vectors.uav.get());
#endif
      // The game doesn't know that its command list restarted, where the first map of a dynamic buffer has to be a discard: its next append
      // would fail, and it writes without a check (the quad ring crashed). So the rings this list mapped are discarded again. Only rings: other
      // dynamic buffers (constants) keep what the later draws read.
      std::vector<com_ptr<ID3D11Buffer>> rings = std::exchange(mapped_buffers, {}); // Before the finish, which clears them
      if (!std::ranges::contains(rings, split.quads.get(), &com_ptr<ID3D11Buffer>::get))
      {
         rings.push_back(split.quads);
      }
      if (FAILED(native_device_context->FinishCommandList(TRUE, &split.partial)))
      {
         device_data.sr_suppressed = true;
         return;
      }
      for (const auto& buffer : rings)
      {
         if (D3D11_MAPPED_SUBRESOURCE mapped; SUCCEEDED(native_device_context->Map(buffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         {
            // d3d11.dll's own command lists (AMD) crash on a discard without a write
            *static_cast<volatile uint8_t*>(mapped.pData) = 0;
            native_device_context->Unmap(buffer.get(), 0);
         }
      }
   }

   // For the game's "FinishCommandList" (command list, then deferred context) and "ExecuteCommandList" (immediate context, then command list,
   // before it runs)
   static void OnExecuteSecondaryCommandList(reshade::api::command_list* cmd_list, reshade::api::command_list* secondary_cmd_list)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& game_device_data = GetGameDeviceData(*device_data);
      auto* const native = reinterpret_cast<ID3D11DeviceChild*>(cmd_list->get_native());
      if (com_ptr<ID3D11CommandList> finished; SUCCEEDED(native->QueryInterface(&finished)))
      {
         if (secondary_cmd_list->get_native() != game_device_data.split_context)
            return;
         if (game_device_data.split.partial)
         {
            game_device_data.split.remainder = finished;
            const uint32_t frame = game_device_data.frame;
            game_device_data.split.frame = frame;
            const std::unique_lock lock(game_device_data.sr_resources_mutex);
            // A command list the game dropped without executing it: by a few frames later the lists of a frame have all run
            std::erase_if(game_device_data.pending_splits, [frame](const auto& entry)
               { return int32_t(frame - entry.second.frame) > 3; });
            game_device_data.pending_splits[reinterpret_cast<uint64_t>(finished.get())] = std::move(game_device_data.split);
         }
         game_device_data.split = {};
         game_device_data.split_context = 0;
         return;
      }

      com_ptr<ID3D11DeviceContext> native_device_context;
      if (FAILED(native->QueryInterface(&native_device_context)))
         return;
      YakuzaLikeADragonDeviceData::SRSplit split;
      {
         const std::unique_lock lock(game_device_data.sr_resources_mutex);
         const auto it = game_device_data.pending_splits.find(secondary_cmd_list->get_native());
         if (it == game_device_data.pending_splits.end())
            return;
         split = std::move(it->second);
         game_device_data.pending_splits.erase(it);
      }

      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context.get(), device_data->uav_max_count);
      compute_state.Cache(native_device_context.get(), device_data->uav_max_count);
      // Always, even if the upscaler went away meanwhile: it starts the game's command list
      native_device_context->ExecuteCommandList(split.partial.get(), FALSE);

      const bool output_recreated = split.output.texture != game_device_data.sr_drawn_output;
      bool drawn = false;
      if (native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && game_device_data.sr_active)
      {
         const SRDrawLock sr = LockSRForDraw(*device_data);
         if (sr.implementation)
         {
#if DEVELOPMENT
            const float jitter_scale = g_sr_jitter_scale;
            const float motion_vector_scale = g_sr_mv_scale;
#else
            constexpr float jitter_scale = 1.f;
            constexpr float motion_vector_scale = 1.f;
#endif
            // The scene already has the game's eye adaptation in it: the lighting, sky and particles multiply by it (t19[0]), and the tonemap's
            // curve keeps 0.18. So what's left is the user's exposure. Luma TAA doesn't read it, nor DLSS's presets L and M.
            com_ptr<ID3D11Device> native_device;
            native_device_context->GetDevice(&native_device);
            const bool pass_exposure = EnsureTextureViews(native_device.get(), uint2{1, 1}, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &game_device_data.sr_exposure);
            if (pass_exposure)
            {
               // The upscalers multiply the scene by it: the tonemap's input
               const float exposure[4] = {(std::max)(cb_luma_global_settings.GameSettings.Exposure, 0.01f)};
               native_device_context->ClearUnorderedAccessViewFloat(game_device_data.sr_exposure.uav.get(), exposure);
            }
            const SR::SettingsData settings_data = {
               .output_width = split.size.x,
               .output_height = split.size.y,
               .render_width = split.size.x,
               .render_height = split.size.y,
               // The linear scene, before the tonemap
               .hdr = true,
               .inverted_depth = true,
               // Both of the game's cameras are without it
               .mvs_jittered = false,
               // UV deltas, previous minus current
               .mvs_x_scale = float(split.size.x) * motion_vector_scale,
               .mvs_y_scale = float(split.size.y) * motion_vector_scale,
               .auto_exposure = !pass_exposure && sr.type != SR::Type::FSR,
               .exposure_texture = pass_exposure,
               // XeSS's responsive pixel mask, a flag of its context
               .reactive_mask = sr.type == SR::Type::XeSS && split.reactive_mask.texture,
               .render_preset = dlss_render_preset,
            };
            sr.implementation->UpdateSettings(sr.instance_data, native_device_context.get(), settings_data);
            com_ptr<ID3D11Resource> color;
            split.color_srv->GetResource(&color);
            const SR::SuperResolutionImpl::DrawData draw_data = {
               .reset = device_data->force_reset_sr || split.reset || output_recreated,
               .output_recreated = output_recreated,
               .output_color = split.output.texture.get(),
               .source_color = color.get(),
               .motion_vectors = split.motion_vectors.texture.get(),
               .depth_buffer = split.device_depth.texture.get(),
               .exposure = game_device_data.sr_exposure.texture.get(),
               // FSR reads both, Luma TAA and XeSS the reactive one, DLSS neither (DLSS-Best-Practices TRN-2)
               .bias_mask = split.reactive_mask.texture.get(),
               .transparency_alpha = split.transparency_mask.texture.get(),
               .render_width = split.size.x,
               .render_height = split.size.y,
               // As applied (pixels, +y down)
               .jitter_x = split.jitter[0] * jitter_scale,
               .jitter_y = split.jitter[1] * jitter_scale,
               .vert_fov = split.vertical_fov,
               .near_plane = split.near_plane,
               .far_plane = split.far_plane,
            };
            drawn = sr.implementation->Draw(sr.instance_data, native_device_context.get(), draw_data);
            device_data->has_drawn_sr = drawn && sr.implementation->IsReady(sr.instance_data);
         }
         // Back to the game's TAA until the upscaler is picked again
         device_data->sr_suppressed = !drawn;
      }
      if (drawn)
      {
         game_device_data.sr_drawn_output = split.output.texture;
#if DEVELOPMENT
         game_device_data.sr_draws++;
#endif
      }
      else
      {
         // The rest of the list reads the output: the current scene, never a stale one
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         DrawRCAS(native_device_context.get(), *device_data, split.color_srv.get(), split.output.rtv.get(), 0.f);
      }
#if DEVELOPMENT
      if (split.reset || device_data->force_reset_sr || output_recreated || !drawn)
      {
         LogSREvent(*device_data, split.reset, output_recreated, drawn, 0, split.size);
      }
      if (native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE)
      {
         com_ptr<ID3D11Resource> color;
         split.color_srv->GetResource(&color);
         ProbeDarkOutput(native_device_context.get(), &game_device_data, color.get(), split.output.texture.get());
      }
#endif
      compute_state.Restore(native_device_context.get());
      graphics_state.Restore(native_device_context.get());
   }

   static void SetMaximumFrameLatency(ID3D11Device* native_device, UINT frames)
   {
      com_ptr<IDXGIDevice1> dxgi_device;
      if (SUCCEEDED(native_device->QueryInterface(&dxgi_device)))
      {
         dxgi_device->SetMaximumFrameLatency(frames);
      }
   }

   // The companion holds the canvas alone, so the game's clears have to reach it too
   static bool OnClearRenderTargetView(reshade::api::command_list* cmd_list, reshade::api::resource_view rtv, const float color[4], uint32_t rect_count, const reshade::api::rect* rects)
   {
      if (rtv.handle == 0)
         return false;
      com_ptr<ID3D11Resource> original;
      reinterpret_cast<ID3D11RenderTargetView*>(rtv.handle)->GetResource(&original);
      auto* const native_device_context = reinterpret_cast<ID3D11DeviceContext*>(cmd_list->get_native());
      if (auto canvas_rtv = FindCanvasView<ID3D11RenderTargetView>(original.get(), CANVAS_RTV_GUID))
      {
         native_device_context->ClearRenderTargetView(canvas_rtv.get(), color);
      }

      // The float and blended motion vectors and the draws mask start each frame with g_buffer4, before the G-buffer and later draws, on the
      // same context
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return false;
      auto& game_device_data = GetGameDeviceData(*device_data);
      const bool float_active = game_device_data.float_motion_vectors_active;
      const bool blended_active = game_device_data.blended_motion_vectors_active;
      const bool reactive_active = game_device_data.reactive_active;
      if (!float_active && !blended_active && !reactive_active)
         return false;
      TextureViews float_motion_vectors;
      TextureViews blended_motion_vectors;
      TextureViews draws_mask;
      {
         const std::shared_lock lock(game_device_data.sr_resources_mutex);
         if (original != game_device_data.float_motion_vectors_source)
            return false;
         float_motion_vectors = game_device_data.sr_float_motion_vectors;
         blended_motion_vectors = game_device_data.sr_blended_motion_vectors;
         draws_mask = game_device_data.sr_draws_mask;
      }
      const bool clear_float = float_active && float_motion_vectors.rtv;
      const bool clear_blended = blended_active && blended_motion_vectors.rtv;
      const bool clear_draws_mask = reactive_active && draws_mask.rtv;
      if (clear_float)
      {
         native_device_context->ClearRenderTargetView(float_motion_vectors.rtv.get(), FLOAT_MOTION_VECTORS_CLEAR);
#if DEVELOPMENT
         game_device_data.mv_counters[YakuzaLikeADragonDeviceData::FLOAT_CLEARED]++;
#endif
      }
      if (clear_blended)
      {
         native_device_context->ClearRenderTargetView(blended_motion_vectors.rtv.get(), BLENDED_MOTION_VECTORS_CLEAR);
      }
      if (clear_draws_mask)
      {
         native_device_context->ClearRenderTargetView(draws_mask.rtv.get(), DRAWS_MASK_CLEAR);
      }
      const uint32_t frame = game_device_data.frame;
      const std::unique_lock clears_lock(game_device_data.target_clears.mutex);
      if (clear_float)
      {
         game_device_data.target_clears.float_motion_vectors = {.texture = float_motion_vectors.texture.get(), .frame = frame};
      }
      if (clear_blended)
      {
         game_device_data.target_clears.blended_motion_vectors = {.texture = blended_motion_vectors.texture.get(), .frame = frame};
      }
      if (clear_draws_mask)
      {
         game_device_data.target_clears.draws_mask = {.texture = draws_mask.texture.get(), .frame = frame};
      }
      return false;
   }

   // Every blend state gives the float motion vector target (only Luma binds it) the blend and write mask of g_buffer4's slot: the decals
   // write g_buffer4 with mask 0, so they must not write it either. ReShade expands a state without independent blending to all targets.
   // The blended target (slot 6, its alpha is RT0's) follows RT0: over it like the scene, its w the opaque motion's remaining weight
   // (w (1 - alpha)); an opaque draw replaces it (w 0); any other blend (additive, multiply) doesn't write it.
   static bool OnCreateBlendState(reshade::api::device* device, reshade::api::pipeline_layout layout, uint32_t subobject_count, const reshade::api::pipeline_subobject* subobjects)
   {
      using reshade::api::blend_factor;
      using reshade::api::blend_op;
      constexpr uint32_t target = MotionVectorPatches::float_motion_vector_target;
      constexpr uint32_t g_buffer4 = target - 1;
      constexpr uint32_t blended = MotionVectorPatches::blended_motion_vector_target;
      for (uint32_t i = 0; i < subobject_count; i++)
      {
         if (subobjects[i].type != reshade::api::pipeline_subobject_type::blend_state)
            continue;
         auto& desc = *static_cast<reshade::api::blend_desc*>(subobjects[i].data);
         // Its draws have RT0 alone
         if (PatchedDraws::IsDualSourceBlend(desc))
            return false;
         desc.blend_enable[target] = desc.blend_enable[g_buffer4];
         desc.logic_op_enable[target] = desc.logic_op_enable[g_buffer4];
         desc.source_color_blend_factor[target] = desc.source_color_blend_factor[g_buffer4];
         desc.dest_color_blend_factor[target] = desc.dest_color_blend_factor[g_buffer4];
         desc.color_blend_op[target] = desc.color_blend_op[g_buffer4];
         desc.source_alpha_blend_factor[target] = desc.source_alpha_blend_factor[g_buffer4];
         desc.dest_alpha_blend_factor[target] = desc.dest_alpha_blend_factor[g_buffer4];
         desc.alpha_blend_op[target] = desc.alpha_blend_op[g_buffer4];
         desc.logic_op[target] = desc.logic_op[g_buffer4];
         desc.render_target_write_mask[target] = desc.render_target_write_mask[g_buffer4];

         const bool over = desc.blend_enable[0] && (desc.source_color_blend_factor[0] == blend_factor::source_alpha || desc.source_color_blend_factor[0] == blend_factor::one) &&
                           desc.dest_color_blend_factor[0] == blend_factor::one_minus_source_alpha && desc.color_blend_op[0] == blend_op::add;
         desc.blend_enable[blended] = true;
         desc.logic_op_enable[blended] = false;
         desc.source_color_blend_factor[blended] = (over ? blend_factor::source_alpha : blend_factor::one);
         desc.dest_color_blend_factor[blended] = (over ? blend_factor::one_minus_source_alpha : blend_factor::zero);
         desc.color_blend_op[blended] = blend_op::add;
         desc.source_alpha_blend_factor[blended] = blend_factor::zero;
         desc.dest_alpha_blend_factor[blended] = (over ? blend_factor::one_minus_source_alpha : blend_factor::zero);
         desc.alpha_blend_op[blended] = blend_op::add;
         desc.render_target_write_mask[blended] = (over || !desc.blend_enable[0] ? 0xF : 0x0);

         // The masks keep the strongest draw per pixel (as Core's "PatchedDraws::OnCreateBlendState")
         constexpr uint32_t reactive = MotionVectorPatches::reactive_target;
         desc.blend_enable[reactive] = true;
         desc.logic_op_enable[reactive] = false;
         desc.source_color_blend_factor[reactive] = desc.dest_color_blend_factor[reactive] = blend_factor::one;
         desc.source_alpha_blend_factor[reactive] = desc.dest_alpha_blend_factor[reactive] = blend_factor::one;
         desc.color_blend_op[reactive] = desc.alpha_blend_op[reactive] = blend_op::max;
         desc.render_target_write_mask[reactive] = 0x3;
         return true;
      }
      return false;
   }

   static void OnMapBufferRegion(reshade::api::device* device, reshade::api::resource resource, uint64_t offset, uint64_t size, reshade::api::map_access access, void** data)
   {
      PreviousPositions::OnMap(resource.handle, offset, access, data);
      if (access != reshade::api::map_access::write_discard && access != reshade::api::map_access::write_only)
         return;
      auto* const buffer = reinterpret_cast<ID3D11Buffer*>(resource.handle);
      // An append (NO_OVERWRITE, which ReShade reports as "write_only": a dynamic buffer has no other write map) marks a ring: its draws only read
      // what was appended right before them
      UINT data_size = 0;
      bool ring = buffer->GetPrivateData(RING_BUFFER_GUID, &data_size, nullptr) == S_OK;
      if (!ring && access == reshade::api::map_access::write_only)
      {
         constexpr uint8_t mark = 1;
         buffer->SetPrivateData(RING_BUFFER_GUID, sizeof(mark), &mark);
         ring = true;
      }
      if (!ring || std::ranges::contains(mapped_buffers, buffer, &com_ptr<ID3D11Buffer>::get))
         return;
      mapped_buffers.emplace_back(buffer);
   }

   static void OnUnmapBufferRegion(reshade::api::device* device, reshade::api::resource resource)
   {
      PreviousPositions::OnUnmap(resource.handle);
   }

   static void OnCloseCommandList(reshade::api::command_list* cmd_list)
   {
      PreviousPositions::OnCloseCommandList();
      mapped_buffers.clear();
   }

public:
   // Once per dll load: "OnInit" can run twice
   static void Attach()
   {
      reshade::register_event<reshade::addon_event::clear_render_target_view>(OnClearRenderTargetView);
      reshade::register_event<reshade::addon_event::create_pipeline>(OnCreateBlendState);
      reshade::register_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::register_event<reshade::addon_event::close_command_list>(OnCloseCommandList);
      reshade::register_event<reshade::addon_event::execute_secondary_command_list>(OnExecuteSecondaryCommandList);
#if DEVELOPMENT
      reshade::register_event<reshade::addon_event::copy_resource>(OnCopyResourceCanvasTrap);
      reshade::register_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegionCanvasTrap);
#endif
   }

   static void Detach()
   {
      reshade::unregister_event<reshade::addon_event::clear_render_target_view>(OnClearRenderTargetView);
      reshade::unregister_event<reshade::addon_event::create_pipeline>(OnCreateBlendState);
      reshade::unregister_event<reshade::addon_event::init_pipeline>(OnInitPipeline);
      reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::unregister_event<reshade::addon_event::close_command_list>(OnCloseCommandList);
      reshade::unregister_event<reshade::addon_event::execute_secondary_command_list>(OnExecuteSecondaryCommandList);
#if DEVELOPMENT
      reshade::unregister_event<reshade::addon_event::copy_resource>(OnCopyResourceCanvasTrap);
      reshade::unregister_event<reshade::addon_event::copy_texture_region>(OnCopyTextureRegionCanvasTrap);
#endif
      MinHook::Detach(&update_post_process);
      if (std::exchange(jitter_replaced, false))
      {
         std::ranges::copy(vanilla_jitter_samples, jitter_samples.begin());
      }
   }

   void OnInit(bool async) override
   {
      // b4 is the only free slot. The game uses b8 too: only the display composition needs the Luma data there, and it restores the state after
      // itself. The replaced passes skip it (see "OnDrawOrDispatch()").
      luma_settings_cbuffer_index = 4;
      luma_data_cbuffer_index = 8;
      luma_ui_cbuffer_index = -1;

      // The canvas stays gamma encoded from the tonemap to the present: the UI blends onto it as in vanilla. The tonemap pre-scales it by the
      // game / UI paper white (UI_DRAW_TYPE 2), the present gives code values for a 2.2 display and the composition decodes them.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMUT_MAPPING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // Scene and UI paper white sliders (the UI one needs UI_DRAW_TYPE >= 1 and no OS reference white)
      use_os_reference_white_level = false;

      native_shaders_definitions.emplace("YLAD Motion Vector Decode CS"_h, ShaderDefinition{.file_name = "Luma_YLAD_MotionVectorDecode", .type = reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace("YLAD Motion Vector Decode MS CS"_h,
         ShaderDefinition{.file_name = "Luma_YLAD_MotionVectorDecode", .type = reshade::api::pipeline_subobject_type::compute_shader, .defines_data = {{"DEPTH_MULTISAMPLED", "1"}}});
      sr_game_tooltip = "Needs Anti-Aliasing set to TAA in the game's options, which it replaces.\n";

      default_luma_global_game_settings = {
         .Exposure = 1.f,
         .Contrast = 1.f,
         .Saturation = 1.f,
         .HighlightsDesaturation = 0.f,
         .ColorGradingIntensity = 1.f,
         .Dithering = 1.f,
         .VideoAutoHDREnable = 1.f,
         .VideoAutoHDRBoost = 0.5f,
      };
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;
#if DEVELOPMENT
      auto& gs = cb_luma_global_settings.GameSettings;
      Mcp::RegisterValues({{"exposure", &gs.Exposure, 0.f, 2.f}, {"contrast", &gs.Contrast, 0.f, 2.f}, {"saturation", &gs.Saturation, 0.f, 2.f},
         {"highlights_desaturation", &gs.HighlightsDesaturation, 0.f, 1.f}, {"color_grading_intensity", &gs.ColorGradingIntensity, 0.f, 1.f},
         {"dithering", &gs.Dithering, 0.f, 1.f}, {"video_auto_hdr", &gs.VideoAutoHDREnable, 0.f, 1.f}, {"video_auto_hdr_boost", &gs.VideoAutoHDRBoost, 0.f, 1.f}});
      Mcp::RegisterToggles({{"upgrade_canvas", &upgrade_canvas}, {"complete_motion_vectors", &complete_motion_vectors}, {"float_motion_vectors", &float_motion_vectors}, { "blended_motion_vectors",
                               &blended_motion_vectors }});
      Mcp::RegisterValues({{"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"sr_jitter_scale", &g_sr_jitter_scale, -1.f, 1.f}, {"sr_mv_scale", &g_sr_mv_scale, -1.f, 1.f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f}});
      Mcp::RegisterToggles({{ "sr_reactive_enable",
         &g_sr_reactive_enable }});
      Mcp::RegisterInts({{"mv_debug_view",
         &g_mv_debug_view,
         MV_DEBUG_VIEW_OFF,
         MV_DEBUG_VIEW_FIRST_MASK + 1}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("sr.output", sr_output.texture), MCP_GAME_TEXTURE("sr.motion_vectors", sr_motion_vectors.texture), MCP_GAME_TEXTURE("sr.device_depth", sr_device_depth.texture), MCP_GAME_TEXTURE("sr.exposure", sr_exposure.texture), MCP_GAME_TEXTURE("mv.float", sr_float_motion_vectors.texture), MCP_GAME_TEXTURE("mv.blended", sr_blended_motion_vectors.texture), MCP_GAME_TEXTURE("sr.reactive", sr_reactive_mask.texture), MCP_GAME_TEXTURE("sr.transparency", sr_transparency_mask.texture), MCP_GAME_TEXTURE("sr.draws_mask", sr_draws_mask.texture)});
      // The game's targets the upscaler and the patched draws follow
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("sr.scene_color", scene_color), MCP_GAME_TEXTURE("sr.scene_depth", scene_depth), MCP_GAME_TEXTURE("mv.g_buffer4", float_motion_vectors_source), MCP_GAME_TEXTURE("canvas.companion", canvas_companion)});
      Mcp::RegisterShaderTags("blended", BLENDED_PIXEL_SHADERS);
      Mcp::RegisterShaderTags("sea", SEA_PIXEL_SHADERS);
      Mcp::RegisterShaderTags("grass", GRASS_VERTEX_SHADERS);
      Mcp::RegisterShaderTags("fur", FUR_VERTEX_SHADERS);
      Mcp::RegisterShaderTags("diamond", std::span(&DIAMOND_VERTEX_SHADER, 1));
#endif
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto* const game_device_data = new YakuzaLikeADragonDeviceData;
      device_data.game = game_device_data;
#if DEVELOPMENT
      const auto& positions = game_device_data->previous_positions;
      Mcp::RegisterCounters({{"mv.replaced", &positions.last_frame_outcomes[PreviousPositions::OUTCOME_REPLACED]},
                               {"mv.replaced_palette", &positions.last_frame_outcomes[PreviousPositions::OUTCOME_PALETTE]},
                               {"mv.static", &positions.last_frame_outcomes[PreviousPositions::OUTCOME_STATIC]},
                               {"mv.engine", &positions.last_frame_outcomes[PreviousPositions::OUTCOME_ENGINE]},
                               {"mv.no_upload", &positions.last_frame_outcomes[PreviousPositions::OUTCOME_NO_UPLOAD]},
                               {"mv.unmatched", &positions.last_frame_outcomes[PreviousPositions::OUTCOME_UNMATCHED]},
                               {"mv.misplaced", &positions.last_frame_misplaced},
                               {"mv.float_draws", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::FLOAT_DRAWS]},
                               {"mv.float_refused", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::FLOAT_REFUSED]},
                               {"mv.float_cleared", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::FLOAT_CLEARED]},
                               {"mv.float_split_cleared", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::FLOAT_SPLIT_CLEARED]},
                               {"mv.blended_draws", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::BLENDED_DRAWS]},
                               {"mv.blended_refused", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::BLENDED_REFUSED]},
                               {"mv.grass_previous_copies", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::GRASS_PREVIOUS_COPIES]},
                               {"mv.gs_patched_draws", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::GS_PATCHED_DRAWS]},
                               {"mv.reactive_draws", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::REACTIVE_DRAWS]},
                               {"canvas.unlisted_writes", &game_device_data->last_frame_mv_counters[YakuzaLikeADragonDeviceData::CANVAS_UNLISTED_WRITES]},
                               {"sr.draws", &game_device_data->sr_draws},
                               {"sr.events", &game_device_data->sr_events_reported},
                               {"sr.dark_frames", &game_device_data->sr_dark_frames},
                               {"sr.refusals", &game_device_data->last_frame_sr_refusals},
                               { "sr.no_constants",
                                  &game_device_data->sr_no_constants }},
         game_device_data);
      Mcp::RegisterMotionVectorPatches(game_device_data, [game_device_data]
         {
            std::vector<Mcp::MotionVectorPatchRecord> records;
            game_device_data->previous_positions.AppendPatchRecords(&records);
            const auto append = [&](uint64_t key, const char* patch, const YakuzaLikeADragonDeviceData::PatchedPixelShader& pixel_shader, std::string variant = {})
            {
               const bool patched = pixel_shader.shader != nullptr;
               records.push_back({.hash = uint32_t(key), .variant = std::move(variant), .patch = patch, .patched = patched, .refusal = (patched ? std::string() : pixel_shader.refusal)});
            };
            {
               const std::shared_lock lock(game_device_data->float_motion_vector_shaders_mutex);
               for (const auto& [hash, pixel_shader] : game_device_data->float_motion_vector_shaders)
               {
                  append(hash, "FLOAT_MV", pixel_shader);
               }
            }
            {
               // Keyed by pixel shader hash, then vertex shader hash
               const std::shared_lock lock(game_device_data->blended_motion_vector_shaders_mutex);
               for (const auto& [key, pixel_shader] : game_device_data->blended_motion_vector_shaders)
               {
                  append(key >> 32, "BLENDED_MV", pixel_shader, std::format("VS 0x{:08X}", uint32_t(key)));
               }
            }
            // By "MotionVectorPatch::ReactiveMode"
            static constexpr const char* reactive_names[] = {"REACTIVE_ALPHA", "REACTIVE_ADDITIVE", "REACTIVE_ALPHA_MOTION_VECTORS", "REACTIVE_PREMULTIPLIED", "REACTIVE_ADDITIVE_ONE"};
            static_assert(std::size(reactive_names) == std::tuple_size_v<decltype(YakuzaLikeADragonDeviceData::reactive_pixel_shaders)>);
            const std::shared_lock lock(game_device_data->reactive_shaders_mutex);
            for (size_t mode = 0; mode < game_device_data->reactive_pixel_shaders.size(); mode++)
            {
               for (const auto& [hash, pixel_shader] : game_device_data->reactive_pixel_shaders[mode])
               {
                  append(hash, reactive_names[mode], pixel_shader);
               }
            }
            return records; });
#endif
   }

   void OnDestroyDeviceData(DeviceData& device_data) override
   {
#if DEVELOPMENT
      Mcp::Unregister(device_data.game);
#endif
      Game::OnDestroyDeviceData(device_data);
   }

   // The game sizes its occlusion predicate rings with "GetMaximumFrameLatency()", read once at init (0x1403CC25C), but always indexes
   // them modulo 3. Core's latency of 1 makes it begin predicates past the end of a 1 slot ring (a crash), so it only applies once the game has
   // drawn its own final pass: the swapchain already presents before the game reads the latency.
   void OnInitDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      SetMaximumFrameLatency(native_device, 3);
      HookJitter();
   }

   // A resize or a display mode change might run the game's init again: it would read the lowered latency (the same crash, also with a
   // latency set by another mod). Back to 3 until the game draws its final pass again.
   void OnInitSwapchain(reshade::api::swapchain* swapchain) override
   {
      reshade::api::device* const device = swapchain->get_device();
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& game_device_data = GetGameDeviceData(*device_data);
      game_device_data.has_drawn_present = false;
      game_device_data.frame_latency_lowered = false;
      SetMaximumFrameLatency(reinterpret_cast<ID3D11Device*>(device->get_native()), 3);
   }

   void CleanExtraSRResources(DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // A pending split holds its own references
      const std::unique_lock lock(game_device_data.sr_resources_mutex);
      game_device_data.sr_output = {};
      game_device_data.sr_motion_vectors = {};
      game_device_data.sr_device_depth = {};
      game_device_data.sr_float_motion_vectors = {};
      game_device_data.float_motion_vectors_source.reset();
      game_device_data.sr_blended_motion_vectors = {};
      game_device_data.scene_color.reset();
      game_device_data.scene_depth.reset();
      game_device_data.scene_depth_srv.reset();
      game_device_data.sr_drawn_output.reset();
      game_device_data.sr_exposure = {};
      game_device_data.sr_draws_mask = {};
      game_device_data.sr_reactive_mask = {};
      game_device_data.sr_transparency_mask = {};
      game_device_data.sr_reactive_constants.reset();
      {
         const std::unique_lock clears_lock(game_device_data.target_clears.mutex);
         game_device_data.target_clears.float_motion_vectors = {};
         game_device_data.target_clears.blended_motion_vectors = {};
         game_device_data.target_clears.draws_mask = {};
      }
#if DEVELOPMENT
      game_device_data.dark_output_probe = {};
#endif
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (original_shader_hashes.Contains(PRESENT_HASH, reshade::api::shader_stage::pixel))
      {
         game_device_data.has_drawn_present = true;
      }
      if (original_shader_hashes.Contains(TAA_HASH, reshade::api::shader_stage::pixel))
      {
         game_device_data.has_drawn_taa = true;
         device_data.taa_detected = true;
      }
      if (original_shader_hashes.Contains(COLOR_CORRECTION_HASH, reshade::api::shader_stage::pixel))
      {
         device_data.has_drawn_main_post_processing = true;
         game_device_data.has_drawn_color_correction = true;
      }
      if (original_shader_hashes.Contains(TAA_ADJUST_HASH, reshade::api::shader_stage::pixel) && StartSuperResolution(native_device, native_device_context, device_data))
         return DrawOrDispatchOverrideType::Skip;
      if (game_device_data.split_context == reinterpret_cast<uint64_t>(native_device_context))
      {
         if (original_shader_hashes.Contains(TAA_HASH, reshade::api::shader_stage::pixel))
         {
            SplitForSuperResolution(native_device_context, cmd_list_data, device_data);
            return DrawOrDispatchOverrideType::Skip;
         }
         if (original_shader_hashes.Contains(TAA_SHARPNESS_HASH, reshade::api::shader_stage::pixel))
         {
            com_ptr<ID3D11RenderTargetView> scene_rtv;
            native_device_context->OMGetRenderTargets(1, &scene_rtv, nullptr);
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            DrawRCAS(native_device_context, device_data, game_device_data.split.output.srv.get(), scene_rtv.get(), g_rcas_sharpness);
            return DrawOrDispatchOverrideType::Skip;
         }
      }
      // Only the patched grass reads the copy, and only while the previous positions are active (any TAA)
      if (game_device_data.previous_positions.IsActive() && original_shader_hashes.Contains(GRASS_INSTANCES_HASH, reshade::api::shader_stage::compute))
      {
         CopyPreviousGrassInstances(native_device, native_device_context, &game_device_data);
      }
      uint32_t vertex_shader_hash = 0;
      PreviousPositions::Bound vertex_shader_bound = PreviousPositions::Bound::NOT_PATCHABLE;
      if (original_shader_hashes.HasAny(reshade::api::shader_stage::vertex) && !cmd_list_data.pipeline_state_has_custom_vertex_shader)
      {
         vertex_shader_hash = uint32_t(original_shader_hashes.vertex_shaders[0]);
         if (std::ranges::contains(GRASS_VERTEX_SHADERS, vertex_shader_hash))
         {
            BindPreviousGrassInstances(native_device, native_device_context, cmd_list_data, game_device_data);
         }
         vertex_shader_bound = DrawWithPreviousPosition(native_device, native_device_context, cmd_list_data, device_data, vertex_shader_hash);
         if (vertex_shader_bound != PreviousPositions::Bound::NOT_PATCHABLE && game_device_data.sr_active && !game_device_data.scene_depth_found)
         {
            FindSceneDepth(native_device, native_device_context, &game_device_data);
         }
         // The diamonds' patched vertex and geometry shaders only work together; the fur's geometry shader works with either vertex shader
         if (vertex_shader_hash == DIAMOND_VERTEX_SHADER)
         {
            DrawWithPreviousGeometry(native_device, native_device_context, cmd_list_data, &game_device_data, vertex_shader_bound == PreviousPositions::Bound::PATCHED);
         }
         else if (std::ranges::contains(FUR_VERTEX_SHADERS, vertex_shader_hash))
         {
            DrawWithPreviousGeometry(native_device, native_device_context, cmd_list_data, &game_device_data, game_device_data.blended_motion_vectors_active);
         }
      }
      if (original_shader_hashes.HasAny(reshade::api::shader_stage::pixel) && !cmd_list_data.pipeline_state_has_custom_pixel_shader)
      {
         const uint32_t pixel_shader_hash = uint32_t(original_shader_hashes.pixel_shaders[0]);
         const bool sea = std::ranges::contains(SEA_PIXEL_SHADERS, pixel_shader_hash);
         if (sea || std::ranges::contains(BLENDED_PIXEL_SHADERS, pixel_shader_hash))
         {
            DrawWithBlendedMotionVectors(native_device, native_device_context, cmd_list_data, device_data, pixel_shader_hash, sea, vertex_shader_hash, vertex_shader_bound);
         }
         else if (!DrawWithReactiveMask(native_device, native_device_context, cmd_list_data, device_data, pixel_shader_hash))
         {
            DrawWithFloatMotionVectors(native_device, native_device_context, cmd_list_data, device_data, pixel_shader_hash);
         }
      }
      else
      {
         UnbindMotionVectorTarget(native_device_context, cmd_list_data);
      }
      if (is_custom_pass)
      {
         // Without the Luma data: no replacement reads it, and the game's later draws would find it in b8 instead of their own buffer
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, stages, LumaConstantBufferType::LumaSettings);
         updated_cbuffers = true;
      }
#if DEVELOPMENT
      if (!upgrade_canvas)
         return DrawOrDispatchOverrideType::None;
#endif
      if (original_shader_hashes.HasAny(reshade::api::shader_stage::pixel))
      {
         RedirectCanvas(native_device, native_device_context, &game_device_data, uint32_t(original_shader_hashes.pixel_shaders[0]));
      }
#if DEVELOPMENT
      else if (original_shader_hashes.HasAny(reshade::api::shader_stage::compute))
      {
         std::array<com_ptr<ID3D11UnorderedAccessView>, D3D11_1_UAV_SLOT_COUNT> uavs;
         native_device_context->CSGetUnorderedAccessViews(0, device_data.uav_max_count, &uavs[0]);
         for (const auto& uav : uavs)
         {
            CountUnlistedCanvasWrite(&game_device_data, uav.get(), "compute shader", uint32_t(original_shader_hashes.compute_shaders[0]));
         }
      }
#endif
      return DrawOrDispatchOverrideType::None;
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (!game_device_data.frame_latency_lowered && game_device_data.has_drawn_present)
      {
         game_device_data.frame_latency_lowered = true;
         SetMaximumFrameLatency(native_device, 1);
      }
      // A game update that changed the tonemap's shader would leave the mod off silently: the replacements match by hash
      if (game_device_data.has_drawn_present && !game_device_data.has_drawn_color_correction && ++game_device_data.frames_without_color_correction == 3600)
      {
         reshade::log::message(reshade::log::level::warning, std::format("[YLAD] The game's tonemap (0x{:08X}) hasn't drawn in 3600 frames: HDR is off. A game update might have changed it.", COLOR_CORRECTION_HASH).c_str());
      }

      // The menus draw the world with a camera that never moves, and no TAA
      bool enabled = game_device_data.has_drawn_taa.exchange(false);
#if DEVELOPMENT
      enabled &= complete_motion_vectors;
#endif
      game_device_data.previous_positions.OnPresent(enabled);

      const bool sr_active = LatchSRFrame(device_data);
      game_device_data.sr_active = sr_active;
      bool float_motion_vectors_active = sr_active;
      bool blended_motion_vectors_active = sr_active;
#if DEVELOPMENT
      float_motion_vectors_active &= float_motion_vectors;
      blended_motion_vectors_active &= blended_motion_vectors;
      for (size_t i = 0; i < game_device_data.mv_counters.size(); i++)
      {
         game_device_data.last_frame_mv_counters[i] = game_device_data.mv_counters[i].exchange(0);
      }
      game_device_data.sr_events_reported = game_device_data.sr_events;
      game_device_data.last_frame_sr_refusals = game_device_data.sr_refusals.exchange(0);
#endif
      game_device_data.float_motion_vectors_active = float_motion_vectors_active;
      game_device_data.blended_motion_vectors_active = blended_motion_vectors_active;
      // The upscalers that read a reactive mask (DLSS doesn't)
      game_device_data.reactive_active = sr_active && g_sr_reactive_enable && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA || device_data.sr_type == SR::Type::XeSS);
      game_device_data.frame++;
      game_device_data.scene_depth_found = false;
      {
         const std::unique_lock lock(jitter_override.mutex);
         jitter_override.sample = (sr_active ? std::optional(GetSRJitter(device_data, device_data.GetSRInstanceData())) : std::nullopt);
      }
      // The immediate context's thread: its list of mapped rings never closes
      mapped_buffers.clear();
      // Anti-aliasing only: the render and output heights are the same
      SetTextureMipLodBias(nullptr, device_data, (sr_active ? SR::GetMipLODBias(device_data.sr_type, 1.f, 1.f) : 0.f));
#if DEVELOPMENT
      const std::shared_lock lock(game_device_data.sr_resources_mutex);
      UpdateMVDebugView(device_data, g_mv_debug_view, game_device_data.sr_motion_vectors.texture.get(), true, {game_device_data.sr_reactive_mask.texture.get(), game_device_data.sr_transparency_mask.texture.get()});
#endif
   }

   void LoadConfigs() override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", gs.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;
      const auto& gs_def = default_luma_global_game_settings;
      ImGui::SeparatorText("Anti-Aliasing");
      // RCAS only runs in place of the TAA's sharpening, with the upscaler
      ImGui::BeginDisabled(device_data.sr_type == SR::Type::None);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
      ImGui::EndDisabled();

      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, gs_def.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, gs_def.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, gs_def.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightsDesaturation, gs_def.HighlightsDesaturation, 0.f, 1.f,
         "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");
      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &gs.ColorGradingIntensity, gs_def.ColorGradingIntensity, 0.f, 1.f,
         "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      ImGui::SeparatorText("Effects");
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &gs.VideoAutoHDREnable, gs_def.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");
      if (gs.VideoAutoHDREnable > 0.5f)
      {
         DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &gs.VideoAutoHDRBoost, gs_def.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      }
      DrawSettingCheckbox("Dithering", "Dithering", &gs.Dithering, gs_def.Dithering, "Reduces gradient banding.");

#if DEVELOPMENT
      ImGui::SeparatorText("Motion Vectors (DLSS/FSR/XeSS/Luma TAA)");
      DrawMVDebugViewCombo(&g_mv_debug_view, {"Reactive Mask", "T&C Mask"});
      ImGui::Checkbox("Previous Positions", &complete_motion_vectors);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Object motion the game's vertex shaders leave out (props, characters, wind, grass), from last frame's constants. Not saved.");
      }
      ImGui::Checkbox("Float Motion Vectors", &float_motion_vectors);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("The G-buffer's motion at full precision instead of the game's 9 bit packing. Not saved.");
      }
      ImGui::Checkbox("Blended Motion Vectors", &blended_motion_vectors);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Motion of glass, wires, signs and the sea, blended over the opaque motion by their alpha. Not saved.");
      }
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("FSR's, Luma TAA's and XeSS's masks from the blended draws without motion vectors (particles, glows). Not saved.");
      }
      ImGui::SliderFloat("Reactive Scale", &g_sr_reactive_scale, 0.f, 4.f, "%.2f");
      ImGui::SliderFloat("Reactive Threshold", &g_sr_reactive_threshold, 0.f, 1.f, "%.2f");
      ImGui::TextDisabled("Reactive draws %u", GetGameDeviceData(device_data).last_frame_mv_counters[YakuzaLikeADragonDeviceData::REACTIVE_DRAWS]);
#endif
   }

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Yakuza: Like a Dragon\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR and DLAA, FSR 3/4 or XeSS native anti-aliasing or Luma TAA.\n"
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
                  "\nMinHook"
                  "\nAMD FidelityFX (RCAS + FSR)"
                  "\nNVIDIA NGX (DLSS)"
                  "\nIntel XeSS");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      Globals::SetGlobals(PROJECT_NAME, "Yakuza: Like a Dragon Luma mod", "", 1);

      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      // The canvas the UI blends onto, which the present reads
      texture_upgrade_formats = {
         reshade::api::format::b8g8r8a8_unorm,
         reshade::api::format::b8g8r8a8_unorm_srgb,
         reshade::api::format::b8g8r8a8_typeless,
      };
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio;
      // For the upscaler's mip bias (see "OnPresent")
      enable_samplers_upgrade = true;

#if DEVELOPMENT
      forced_shader_names.emplace(0xB93512B6, "TAA Adjust");
      forced_shader_names.emplace(0x33778CAE, "TAA");
      forced_shader_names.emplace(0xC054F10E, "TAA Sharpness");
      forced_shader_names.emplace(0xEE858EE5, "Color Correction");
      forced_shader_names.emplace(0x814A9A6B, "Present");
      forced_shader_names.emplace(0xB6329509, "Present 2x2");
      forced_shader_names.emplace(0x1B7A922F, "FXAA");
      forced_shader_names.emplace(0x3EBDA662, "MLAA Filter");
      forced_shader_names.emplace(0x90FA725A, "LDR Effect");
      forced_shader_names.emplace(0xF523AAFC, "LDR Effect Vignette");
      forced_shader_names.emplace(0x2CA72914, "Velocity Restore");
      forced_shader_names.emplace(0xDE8FCE1D, "SSAO");
      forced_shader_names.emplace(0x38765C84, "SSAO Blur V");
      forced_shader_names.emplace(0xC72CD70E, "SSAO Blur H");
      forced_shader_names.emplace(0xE3FFB49E, "SSAO Upsampling");
      forced_shader_names.emplace(0xA2CB0613, "Lighting");
      forced_shader_names.emplace(0x70CA7FB9, "Lighting MS");
      forced_shader_names.emplace(0xD0F81F71, "UI Movie");
      forced_shader_names.emplace(0x26788653, "Overlay Movie");
#endif

      game = new YakuzaLikeADragon();
   }
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      YakuzaLikeADragon::Detach();
   }

   // FALSE when the add-on didn't register with ReShade: then no events either
   if (CoreMain(hModule, ul_reason_for_call, lpReserved) && ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      YakuzaLikeADragon::Attach();
   }

   return TRUE;
}
