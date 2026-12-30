#pragma once

// Included by "main.cpp" after "YakuzaLikeADragonDeviceData".

// The canvas' other passes, see "RedirectCanvas".
static constexpr uint32_t PARTICLE_GLARE_HASH = 0xA37D9749;       // ps_particle_glare
static constexpr uint32_t CANVAS_COPY_HASH = 0xB236AEE0;          // Plain copy of the canvas into the UI's
static constexpr uint32_t UI_QUAD_HASH = 0x406B1825;              // The UI's textured quad, which the pause copies the canvas with
static constexpr uint32_t TRANSITION_CAPTURE_HASH = 0x363B72EF;   // ps_vfx_transition_capture
static constexpr uint32_t TRANSITION_CROSSFADE_HASH = 0xB0D199DC; // fx_vfx_transition_crossfade
static constexpr uint32_t SHADOW_MASK_BLUR_HASHES[] = {0xF772F22B, 0x6F7B8C9F};

// The views of a canvas texture's fp16 companion, stored as private data of the texture, so they are released with it.
static constexpr GUID CANVAS_RTV_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x01}};
static constexpr GUID CANVAS_SRV_GUID = {0x6f0b5c1e, 0x3f0a, 0x4c57, {0x9d, 0x1b, 0x52, 0x7e, 0x0c, 0x8a, 0x41, 0x02}};
static std::shared_mutex canvas_mutex; // Guards creation only, the passes are recorded on several deferred contexts

template <typename View>
static com_ptr<View> FindCanvasView(ID3D11Resource* original, const GUID& guid)
{
   com_ptr<View> view;
   UINT size = sizeof(View*);
   original->GetPrivateData(guid, &size, &view);
   return view;
}

// Returns null if the view's texture has no companion and "create" is false.
template <typename View>
static com_ptr<View> GetCanvasView(ID3D11Device* native_device, ID3D11View* original_view, const GUID& guid, bool create)
{
   if (!original_view)
      return {};
   com_ptr<ID3D11Resource> original;
   original_view->GetResource(&original);
   if (auto view = FindCanvasView<View>(original.get(), guid); !create || view)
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
static std::atomic<bool> canvas_unlisted_write_logged = false;

// A texture is redirected to its companion whenever it has one, so a pooled texture that held the canvas and now holds something else would
// be read from its stale companion. Record-time freshness flags can't fix that, as the command lists are recorded out of order, so writes
// outside "RedirectCanvas" (draws, dispatches, copies) into a texture with a companion are only counted and logged. "target" is the texture
// or a view of it.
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

// The companion views a pass binds in place of the game's (see "RedirectCanvas"): t0, and RT0 alone with the game's depth.
struct CanvasViews
{
   com_ptr<ID3D11ShaderResourceView> srv;
   com_ptr<ID3D11RenderTargetView> rtv;
   com_ptr<ID3D11DepthStencilView> dsv;
};

// The RGBA8 "composite" targets hold the tonemapped image only from the tonemap to the copy into the UI canvas. They come from a pool: in
// other passes and frames, the same textures are the shadow mask or the G-buffer's bit flags, which fp16 breaks (the battle characters
// turned transparent). So only the passes that use them as the canvas get the fp16 companion, instead of Core's mirrors, which follow the
// texture. The pause copies the canvas through more of them (a frozen frame, the blurred menu background), so a copy of the canvas is a
// canvas too. Returns the views "OnDrawOrDispatch" binds instead of the game's, creating the companion if needed.
static CanvasViews RedirectCanvas(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, YakuzaLikeADragonDeviceData* game_device_data, uint32_t pixel_shader_hash)
{
   bool reads = false;
   bool writes = false;
   bool creates = false;
   switch (pixel_shader_hash)
   {
   case COLOR_CORRECTION_HASH:
      writes = creates = true;
      break;
   case PARTICLE_GLARE_HASH:
   case MOVIE_HASHES[0]: // ps_overlay_movie
      writes = true;
      break;
   case CANVAS_COPY_HASH:
   case UI_QUAD_HASH:
   case TRANSITION_CAPTURE_HASH:
   case TRANSITION_CROSSFADE_HASH:
      reads = writes = true;
      break;
   case SHADOW_MASK_BLUR_HASHES[0]: // The same pooled texture, before the tonemap writes the companion again (menu, battle)
   case SHADOW_MASK_BLUR_HASHES[1]:
      return {};
   default:
      // fx_ldr_effect: the plain copy, the vignette (vg) and chromatic aberration (ca) permutations
      if (pixel_shader_hash == LDR_EFFECT_PLAIN_HASH || std::ranges::contains(LDR_EFFECT_HASHES, pixel_shader_hash))
      {
         reads = writes = creates = true;
         break;
      }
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
      return {};
   }

   CanvasViews canvas;
   if (reads)
   {
      com_ptr<ID3D11ShaderResourceView> srv;
      native_device_context->PSGetShaderResources(0, 1, &srv);
      canvas.srv = GetCanvasView<ID3D11ShaderResourceView>(native_device, srv.get(), CANVAS_SRV_GUID, false);
      creates = creates || canvas.srv;
   }
   if (!writes)
      return canvas;
   com_ptr<ID3D11RenderTargetView> rtv;
   native_device_context->OMGetRenderTargets(1, &rtv, &canvas.dsv);
   D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
   if (rtv)
   {
      rtv->GetDesc(&rtv_desc);
   }
   if (rtv_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
      return canvas;
   canvas.rtv = GetCanvasView<ID3D11RenderTargetView>(native_device, rtv.get(), CANVAS_RTV_GUID, creates);
#if DEVELOPMENT
   if (canvas.rtv && pixel_shader_hash == COLOR_CORRECTION_HASH)
   {
      com_ptr<ID3D11Resource> companion;
      canvas.rtv->GetResource(&companion);
      const std::unique_lock lock(game_device_data->sr_resources_mutex);
      game_device_data->canvas_companion = std::move(companion);
   }
#endif
   return canvas;
}

#if DEVELOPMENT
// Trap for the battle start transition (it darkens the screen, cause unknown): counts the capture and crossfade draws, those that run on a game
// texture instead of a companion, and logs each new shape once (t0 and RT0 texture, companion bound, RT0 blend). Called after "RedirectCanvas".
static void LogTransitionDraw(ID3D11DeviceContext* native_device_context, YakuzaLikeADragonDeviceData* game_device_data, uint32_t pixel_shader_hash, const CanvasViews& canvas)
{
   game_device_data->mv_counters[pixel_shader_hash == TRANSITION_CAPTURE_HASH ? YakuzaLikeADragonDeviceData::TRANSITION_CAPTURES : YakuzaLikeADragonDeviceData::TRANSITION_CROSSFADES]++;
   if (!canvas.srv || !canvas.rtv)
   {
      game_device_data->mv_counters[YakuzaLikeADragonDeviceData::TRANSITION_VANILLA]++;
   }
   com_ptr<ID3D11ShaderResourceView> srv;
   native_device_context->PSGetShaderResources(0, 1, &srv);
   com_ptr<ID3D11RenderTargetView> rtv;
   native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
   com_ptr<ID3D11BlendState> blend_state;
   native_device_context->OMGetBlendState(&blend_state, nullptr, nullptr);
   D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
   if (blend_state)
   {
      blend_state->GetDesc(&blend_desc);
   }
   const auto describe = [](ID3D11View* view)
   {
      if (!view)
         return std::string("none");
      uint4 size = {};
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      GetResourceInfo(view, size, format);
      return std::format("{} {}x{}", GetFormatNameSafe(format), size.x, size.y);
   };
   const D3D11_RENDER_TARGET_BLEND_DESC& rt0_blend = blend_desc.RenderTarget[0];
   std::string line = std::format("[YLAD Transition] {:#010x}: t0 {} (companion {}), RT0 {} (companion {}), blend enable {}, color {} {} op {}, alpha {} {} op {}, mask {:#x}", pixel_shader_hash, describe(srv.get()), bool(canvas.srv),
      describe(rtv.get()), bool(canvas.rtv), rt0_blend.BlendEnable, int(rt0_blend.SrcBlend), int(rt0_blend.DestBlend), int(rt0_blend.BlendOp), int(rt0_blend.SrcBlendAlpha), int(rt0_blend.DestBlendAlpha), int(rt0_blend.BlendOpAlpha),
      rt0_blend.RenderTargetWriteMask);
   {
      const std::unique_lock lock(game_device_data->logged_mutex);
      if (!game_device_data->transition_shapes_logged.insert(line).second)
         return;
   }
   reshade::log::message(reshade::log::level::info, line.c_str());
}
#endif
