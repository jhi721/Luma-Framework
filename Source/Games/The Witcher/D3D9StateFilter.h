#pragma once

#include <array>
#include <bitset>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <utility>

#include <d3d9.h>

#include "..\..\Core\includes\minhook.h"

// Drops the game's redundant D3D9 state calls before dgVoodoo translates them: D3DX effect passes re-apply their whole state, mostly
// with the values already bound (about 70% of a frame's state calls, 2026-12-21). Hooks the device's methods (dgVoodoo's D3D9.dll).
// A shadow of what the device holds skips a set that changes nothing. It's dropped whenever the device state changes outside the
// filtered calls: Reset, a state block's Apply, another device, and every present (a device recreated at the same address keeps
// at most one frame of stale filtering). Calls between BeginStateBlock and EndStateBlock are recorded, so they pass.
// No lock: the game sets states and presents on its main thread.
namespace D3D9StateFilter
{
   // The DEV A/B toggle. Off forwards every call (the shadow keeps tracking, so it's valid when turned on again).
   static bool enabled = true;

   // The filtered methods, for the DEV counters
   enum Method : uint32_t
   {
      RENDER_STATE,
      SAMPLER_STATE,
      TEXTURE,
      VERTEX_SHADER,
      PIXEL_SHADER,
      VS_CONSTANTS,
      PS_CONSTANTS,
      METHODS,
   };
#if DEVELOPMENT
   // The calls forwarded to dgVoodoo and dropped, this frame and the last one (MCP: forwarded then dropped per method)
   static std::array<uint32_t, METHODS> forwarded = {}, dropped = {}, last_forwarded = {}, last_dropped = {};
   static constexpr const char* METHOD_COUNTER_NAMES[METHODS][2] = {
      {"d3d9.render_state.forwarded", "d3d9.render_state.dropped"},
      {"d3d9.sampler_state.forwarded", "d3d9.sampler_state.dropped"},
      {"d3d9.texture.forwarded", "d3d9.texture.dropped"},
      {"d3d9.vertex_shader.forwarded", "d3d9.vertex_shader.dropped"},
      {"d3d9.pixel_shader.forwarded", "d3d9.pixel_shader.dropped"},
      {"d3d9.vs_constants.forwarded", "d3d9.vs_constants.dropped"},
      {"d3d9.ps_constants.forwarded", "d3d9.ps_constants.dropped"},
   };
#endif

   // IDirect3DDevice9 vtable slots, and IDirect3DStateBlock9's Apply
   enum : uint32_t
   {
      SLOT_RESET = 16,
      SLOT_SET_RENDER_STATE = 57,
      SLOT_BEGIN_STATE_BLOCK = 60,
      SLOT_END_STATE_BLOCK = 61,
      SLOT_SET_TEXTURE = 65,
      SLOT_SET_SAMPLER_STATE = 69,
      SLOT_SET_VERTEX_SHADER = 92,
      SLOT_SET_VERTEX_SHADER_CONSTANT_F = 94,
      SLOT_SET_PIXEL_SHADER = 107,
      SLOT_SET_PIXEL_SHADER_CONSTANT_F = 109,
      STATE_BLOCK_SLOT_APPLY = 5,
   };

   static constexpr uint32_t RENDER_STATES = 256; // D3DRS_* end at 209
   static constexpr uint32_t SAMPLERS = 16 + 5;   // 16 pixel samplers, D3DDMAPSAMPLER (256) and 4 vertex samplers (257-260)
   static constexpr uint32_t SAMPLER_STATES = 14; // D3DSAMP_* end at 13
   static constexpr uint32_t VS_CONSTANT_REGISTERS = 256;
   static constexpr uint32_t PS_CONSTANT_REGISTERS = 224;

   struct Shadow
   {
      DWORD render_states[RENDER_STATES] = {};
      std::bitset<RENDER_STATES> render_states_valid;
      DWORD sampler_states[SAMPLERS][SAMPLER_STATES] = {};
      std::bitset<SAMPLERS * SAMPLER_STATES> sampler_states_valid;
      IDirect3DBaseTexture9* textures[SAMPLERS] = {};
      std::bitset<SAMPLERS> textures_valid;
      IDirect3DVertexShader9* vertex_shader = nullptr;
      IDirect3DPixelShader9* pixel_shader = nullptr;
      bool vertex_shader_valid = false;
      bool pixel_shader_valid = false;
      float vs_constants[VS_CONSTANT_REGISTERS][4] = {};
      std::bitset<VS_CONSTANT_REGISTERS> vs_constants_valid;
      float ps_constants[PS_CONSTANT_REGISTERS][4] = {};
      std::bitset<PS_CONSTANT_REGISTERS> ps_constants_valid;

      void Invalidate()
      {
         render_states_valid.reset();
         sampler_states_valid.reset();
         textures_valid.reset();
         vertex_shader_valid = false;
         pixel_shader_valid = false;
         vs_constants_valid.reset();
         ps_constants_valid.reset();
      }
   };
   static Shadow shadow;
   static IDirect3DDevice9* shadow_device = nullptr;
   static bool recording = false;

   // The shadow to filter "device"'s call against, null while recording a state block
   static Shadow* ShadowOf(IDirect3DDevice9* device)
   {
      if (device != shadow_device)
      {
         shadow_device = device;
         recording = false;
         shadow.Invalidate();
      }
      return recording ? nullptr : &shadow;
   }

   // Whether to drop a call that sets what's already set ("same")
   static bool Count(Method method, bool same)
   {
      const bool drop = same && enabled;
#if DEVELOPMENT
      if (drop)
      {
         dropped[method]++;
      }
      else
      {
         forwarded[method]++;
      }
#endif
      return drop;
   }

   // Whether to drop the call: "value" is already set. Stores it either way ("valid" is a bool or a bitset bit).
   template <typename T, typename Valid>
   static bool Drop(Method method, T& stored, Valid&& valid, T value)
   {
      const bool same = valid && stored == value;
      stored = value;
      valid = true;
      return Count(method, same);
   }

   template <uint32_t Registers>
   static bool DropConstants(Method method, float (&stored)[Registers][4], std::bitset<Registers>& valid, UINT start, const float* data, UINT count)
   {
      if (!data || start >= Registers || count > Registers - start)
         return false;
      bool same = true;
      for (UINT i = 0; i < count && same; i++)
         same = valid[start + i];
      same = same && std::memcmp(stored[start], data, count * sizeof(stored[0])) == 0;
      if (!same)
      {
         std::memcpy(stored[start], data, count * sizeof(stored[0]));
         for (UINT i = 0; i < count; i++)
            valid[start + i] = true;
      }
      return Count(method, same);
   }

   // Samplers 0-15, then D3DDMAPSAMPLER and the vertex samplers; SAMPLERS for any other
   static uint32_t SamplerIndex(DWORD sampler)
   {
      if (sampler < 16)
         return sampler;
      if (sampler >= D3DDMAPSAMPLER && sampler <= D3DVERTEXTEXTURESAMPLER3)
         return 16 + (sampler - D3DDMAPSAMPLER);
      return SAMPLERS;
   }

   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*)> reset;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*)> begin_state_block;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DStateBlock9**)> end_state_block;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DStateBlock9*)> state_block_apply;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD)> set_render_state;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*)> set_texture;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD)> set_sampler_state;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*)> set_vertex_shader;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DPixelShader9*)> set_pixel_shader;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT)> set_vs_constant_f;
   static MinHook::HookedFunction<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT)> set_ps_constant_f;

   static HRESULT STDMETHODCALLTYPE Reset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* presentation_parameters)
   {
      const HRESULT result = reset.original(device, presentation_parameters);
      shadow.Invalidate();
      return result;
   }

   static HRESULT STDMETHODCALLTYPE BeginStateBlock(IDirect3DDevice9* device)
   {
      ShadowOf(device);
      recording = true;
      return begin_state_block.original(device);
   }

   static HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DDevice9* device, IDirect3DStateBlock9** state_block)
   {
      recording = false;
      shadow.Invalidate();
      return end_state_block.original(device, state_block);
   }

   static HRESULT STDMETHODCALLTYPE StateBlockApply(IDirect3DStateBlock9* state_block)
   {
      shadow.Invalidate();
      return state_block_apply.original(state_block);
   }

   static HRESULT STDMETHODCALLTYPE SetRenderState(IDirect3DDevice9* device, D3DRENDERSTATETYPE render_state, DWORD value)
   {
      if (Shadow* state = ShadowOf(device); state && render_state < RENDER_STATES && Drop(RENDER_STATE, state->render_states[render_state], state->render_states_valid[render_state], value))
         return S_OK;
      return set_render_state.original(device, render_state, value);
   }

   static HRESULT STDMETHODCALLTYPE SetSamplerState(IDirect3DDevice9* device, DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value)
   {
      const uint32_t index = SamplerIndex(sampler);
      if (Shadow* state = ShadowOf(device); state && index < SAMPLERS && type < SAMPLER_STATES && Drop(SAMPLER_STATE, state->sampler_states[index][type], state->sampler_states_valid[index * SAMPLER_STATES + type], value))
         return S_OK;
      return set_sampler_state.original(device, sampler, type, value);
   }

   // A bound texture or shader is referenced by the device, so its address can't be reused by another one while it's in the shadow
   static HRESULT STDMETHODCALLTYPE SetTexture(IDirect3DDevice9* device, DWORD stage, IDirect3DBaseTexture9* texture)
   {
      const uint32_t index = SamplerIndex(stage);
      if (Shadow* state = ShadowOf(device); state && index < SAMPLERS && Drop(TEXTURE, state->textures[index], state->textures_valid[index], texture))
         return S_OK;
      return set_texture.original(device, stage, texture);
   }

   static HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DDevice9* device, IDirect3DVertexShader9* shader)
   {
      if (Shadow* state = ShadowOf(device); state && Drop(VERTEX_SHADER, state->vertex_shader, state->vertex_shader_valid, shader))
         return S_OK;
      return set_vertex_shader.original(device, shader);
   }

   static HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DDevice9* device, IDirect3DPixelShader9* shader)
   {
      if (Shadow* state = ShadowOf(device); state && Drop(PIXEL_SHADER, state->pixel_shader, state->pixel_shader_valid, shader))
         return S_OK;
      return set_pixel_shader.original(device, shader);
   }

   static HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(IDirect3DDevice9* device, UINT start, const float* data, UINT count)
   {
      if (Shadow* state = ShadowOf(device); state && DropConstants(VS_CONSTANTS, state->vs_constants, state->vs_constants_valid, start, data, count))
         return S_OK;
      return set_vs_constant_f.original(device, start, data, count);
   }

   static HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(IDirect3DDevice9* device, UINT start, const float* data, UINT count)
   {
      if (Shadow* state = ShadowOf(device); state && DropConstants(PS_CONSTANTS, state->ps_constants, state->ps_constants_valid, start, data, count))
         return S_OK;
      return set_ps_constant_f.original(device, start, data, count);
   }

   static void Uninstall()
   {
      MinHook::Detach(&set_ps_constant_f);
      MinHook::Detach(&set_vs_constant_f);
      MinHook::Detach(&set_pixel_shader);
      MinHook::Detach(&set_vertex_shader);
      MinHook::Detach(&set_sampler_state);
      MinHook::Detach(&set_texture);
      MinHook::Detach(&set_render_state);
      MinHook::Detach(&state_block_apply);
      MinHook::Detach(&end_state_block);
      MinHook::Detach(&begin_state_block);
      MinHook::Detach(&reset);
   }

   // Once, on the game's render thread, with its device. All or nothing: the state hooks need the invalidating ones. False on failure.
   static bool Install(IDirect3DDevice9* device)
   {
      void* const* const vtable = *reinterpret_cast<void* const* const*>(device);
      // A state block's Apply: one block's vtable has the method all of them run
      com_ptr<IDirect3DStateBlock9> state_block;
      if (FAILED(device->CreateStateBlock(D3DSBT_PIXELSTATE, &state_block)))
         return false;
      void* const apply = (*reinterpret_cast<void* const* const*>(state_block.get()))[STATE_BLOCK_SLOT_APPLY];

      const bool hooked = MinHook::Attach(&reset, vtable[SLOT_RESET], &Reset) && MinHook::Attach(&begin_state_block, vtable[SLOT_BEGIN_STATE_BLOCK], &BeginStateBlock) &&
                          MinHook::Attach(&end_state_block, vtable[SLOT_END_STATE_BLOCK], &EndStateBlock) && MinHook::Attach(&state_block_apply, apply, &StateBlockApply) &&
                          MinHook::Attach(&set_render_state, vtable[SLOT_SET_RENDER_STATE], &SetRenderState) && MinHook::Attach(&set_texture, vtable[SLOT_SET_TEXTURE], &SetTexture) &&
                          MinHook::Attach(&set_sampler_state, vtable[SLOT_SET_SAMPLER_STATE], &SetSamplerState) &&
                          MinHook::Attach(&set_vertex_shader, vtable[SLOT_SET_VERTEX_SHADER], &SetVertexShader) && MinHook::Attach(&set_pixel_shader, vtable[SLOT_SET_PIXEL_SHADER], &SetPixelShader) &&
                          MinHook::Attach(&set_vs_constant_f, vtable[SLOT_SET_VERTEX_SHADER_CONSTANT_F], &SetVertexShaderConstantF) &&
                          MinHook::Attach(&set_ps_constant_f, vtable[SLOT_SET_PIXEL_SHADER_CONSTANT_F], &SetPixelShaderConstantF);
      if (!hooked)
      {
         Uninstall();
      }
      return hooked;
   }

   // At every present, on the render thread
   static void EndFrame()
   {
#if DEVELOPMENT
      last_forwarded = std::exchange(forwarded, {});
      last_dropped = std::exchange(dropped, {});
#endif
      shadow.Invalidate();
   }
} // namespace D3D9StateFilter
