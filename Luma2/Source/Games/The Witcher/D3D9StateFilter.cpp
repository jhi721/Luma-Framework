#include "D3D9StateFilter.hpp"

#include "Hooks/HookManager.hpp"
#if DEVELOPMENT
#include "Trace/Trace.hpp"
#endif

#include <algorithm>
#include <array>
#include <bitset>
#include <cstring>
#include <utility>

#include <d3d9.h>
#include <wrl/client.h>

namespace D3D9StateFilter {
#if DEVELOPMENT
int32_t Enabled = 1;
#else
constexpr bool Enabled = true;
#endif

namespace {
// The filtered methods, for the development counters
enum class Method : uint8_t
{
   RenderState,
   SamplerState,
   Texture,
   VertexShader,
   PixelShader,
   VertexShaderConstants,
   PixelShaderConstants,
   Count,
};

#if DEVELOPMENT
using Counts = std::array<Totals, size_t(Method::Count)>;
Counts counts; // This frame's so far
Counts last_counts;
#endif

// IDirect3DDevice9 vtable slots, and IDirect3DStateBlock9's Apply
enum Slot : uint32_t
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

constexpr uint32_t RENDER_STATES = 256; // D3DRS_* end at 209
constexpr uint32_t SAMPLERS = 16 + 5; // 16 pixel samplers, D3DDMAPSAMPLER (256) and 4 vertex samplers (257-260)
constexpr uint32_t SAMPLER_STATES = 14; // D3DSAMP_* end at 13
constexpr uint32_t VS_CONSTANT_REGISTERS = 256;
constexpr uint32_t PS_CONSTANT_REGISTERS = 224;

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

Shadow shadow;
IDirect3DDevice9* shadow_device = nullptr;
bool recording = false;
bool installed = false; // Every hook is

// The shadow to filter the call against, null while recording a state block
Shadow* ShadowOf(IDirect3DDevice9* device)
{
   if (!installed)
      return nullptr;
   if (device != shadow_device)
   {
      shadow_device = device;
      recording = false;
      shadow.Invalidate();
   }
   return recording ? nullptr : &shadow;
}

// Whether to drop a call that sets what's already set (`same`)
bool Count([[maybe_unused]] Method method, bool same)
{
   const bool drop = same && Enabled;
#if DEVELOPMENT
   Totals& totals = counts[size_t(method)];
   if (drop)
      totals.dropped++;
   else
      totals.forwarded++;
#endif
   return drop;
}

// Whether to drop the call: `value` is already set. Stores it either way (`valid` is a bool or a bitset's bit).
template <typename T, typename Valid>
bool Drop(Method method, T& stored, Valid&& valid, T value)
{
   const bool same = valid && stored == value;
   stored = value;
   valid = true;
   return Count(method, same);
}

template <uint32_t Registers>
bool DropConstants(Method method, float (&stored)[Registers][4], std::bitset<Registers>& valid, UINT start, const float* data, UINT count)
{
   if (!data || start >= Registers || count > Registers - start)
      return false;
   bool known = true;
   for (UINT i = 0; i < count && known; i++)
      known = valid[start + i];
   const bool same = known && std::memcmp(stored[start], data, count * sizeof(stored[0])) == 0;
   if (!same)
   {
      std::memcpy(stored[start], data, count * sizeof(stored[0]));
      for (UINT i = 0; i < count && !known; i++)
         valid[start + i] = true;
   }
   return Count(method, same);
}

// Samplers 0-15, then D3DDMAPSAMPLER and the vertex samplers; SAMPLERS for any other
uint32_t GetSamplerIndex(DWORD sampler)
{
   if (sampler < 16)
      return sampler;
   if (sampler >= D3DDMAPSAMPLER && sampler <= D3DVERTEXTEXTURESAMPLER3)
      return 16 + (sampler - D3DDMAPSAMPLER);
   return SAMPLERS;
}

// ---- Detours ----

HRESULT(STDMETHODCALLTYPE* original_reset)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_begin_state_block)(IDirect3DDevice9*) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_end_state_block)(IDirect3DDevice9*, IDirect3DStateBlock9**) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_state_block_apply)(IDirect3DStateBlock9*) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_set_render_state)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_set_texture)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_set_sampler_state)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_set_vertex_shader)(IDirect3DDevice9*, IDirect3DVertexShader9*) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_set_pixel_shader)(IDirect3DDevice9*, IDirect3DPixelShader9*) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_set_vs_constant_f)(IDirect3DDevice9*, UINT, const float*, UINT) = nullptr;
HRESULT(STDMETHODCALLTYPE* original_set_ps_constant_f)(IDirect3DDevice9*, UINT, const float*, UINT) = nullptr;

HRESULT STDMETHODCALLTYPE Reset(IDirect3DDevice9* device, D3DPRESENT_PARAMETERS* presentation_parameters)
{
   const HRESULT result = original_reset(device, presentation_parameters);
   shadow.Invalidate();
   return result;
}

HRESULT STDMETHODCALLTYPE BeginStateBlock(IDirect3DDevice9* device)
{
   ShadowOf(device);
   recording = true;
   return original_begin_state_block(device);
}

HRESULT STDMETHODCALLTYPE EndStateBlock(IDirect3DDevice9* device, IDirect3DStateBlock9** state_block)
{
   recording = false;
   shadow.Invalidate();
   return original_end_state_block(device, state_block);
}

HRESULT STDMETHODCALLTYPE StateBlockApply(IDirect3DStateBlock9* state_block)
{
   shadow.Invalidate();
   return original_state_block_apply(state_block);
}

HRESULT STDMETHODCALLTYPE SetRenderState(IDirect3DDevice9* device, D3DRENDERSTATETYPE render_state, DWORD value)
{
   if (Shadow* const state = ShadowOf(device); state && uint32_t(render_state) < RENDER_STATES && Drop(Method::RenderState, state->render_states[render_state], state->render_states_valid[render_state], value))
      return S_OK;
   return original_set_render_state(device, render_state, value);
}

HRESULT STDMETHODCALLTYPE SetSamplerState(IDirect3DDevice9* device, DWORD sampler, D3DSAMPLERSTATETYPE type, DWORD value)
{
   const uint32_t index = GetSamplerIndex(sampler);
   if (Shadow* const state = ShadowOf(device); state && index < SAMPLERS && uint32_t(type) < SAMPLER_STATES &&
      Drop(Method::SamplerState, state->sampler_states[index][type], state->sampler_states_valid[index * SAMPLER_STATES + type], value))
      return S_OK;
   return original_set_sampler_state(device, sampler, type, value);
}

// A bound texture or shader is referenced by the device, so its address can't be reused by another one while it's in the shadow
HRESULT STDMETHODCALLTYPE SetTexture(IDirect3DDevice9* device, DWORD stage, IDirect3DBaseTexture9* texture)
{
   const uint32_t index = GetSamplerIndex(stage);
   if (Shadow* const state = ShadowOf(device); state && index < SAMPLERS && Drop(Method::Texture, state->textures[index], state->textures_valid[index], texture))
      return S_OK;
   return original_set_texture(device, stage, texture);
}

HRESULT STDMETHODCALLTYPE SetVertexShader(IDirect3DDevice9* device, IDirect3DVertexShader9* shader)
{
   if (Shadow* const state = ShadowOf(device); state && Drop(Method::VertexShader, state->vertex_shader, state->vertex_shader_valid, shader))
      return S_OK;
   return original_set_vertex_shader(device, shader);
}

HRESULT STDMETHODCALLTYPE SetPixelShader(IDirect3DDevice9* device, IDirect3DPixelShader9* shader)
{
   if (Shadow* const state = ShadowOf(device); state && Drop(Method::PixelShader, state->pixel_shader, state->pixel_shader_valid, shader))
      return S_OK;
   return original_set_pixel_shader(device, shader);
}

HRESULT STDMETHODCALLTYPE SetVertexShaderConstantF(IDirect3DDevice9* device, UINT start, const float* data, UINT count)
{
   if (Shadow* const state = ShadowOf(device); state && DropConstants(Method::VertexShaderConstants, state->vs_constants, state->vs_constants_valid, start, data, count))
      return S_OK;
   return original_set_vs_constant_f(device, start, data, count);
}

HRESULT STDMETHODCALLTYPE SetPixelShaderConstantF(IDirect3DDevice9* device, UINT start, const float* data, UINT count)
{
   if (Shadow* const state = ShadowOf(device); state && DropConstants(Method::PixelShaderConstants, state->ps_constants, state->ps_constants_valid, start, data, count))
      return S_OK;
   return original_set_ps_constant_f(device, start, data, count);
}

// ---- Install ----

bool IsInModule(const void* address, HMODULE module)
{
   HMODULE owner = nullptr;
   return address && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &owner) && owner == module;
}

// The game's IDirect3DDevice9 (witcher.exe 1.5 EE's global at 0xC587BC). Null unless it holds one of D3D9.dll's devices (another exe
// build).
IDirect3DDevice9* GetGameDevice()
{
   const auto* const global = reinterpret_cast<IDirect3DDevice9* const*>(0xC587BC);
   const HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
   if (!d3d9 || !IsInModule(global, GetModuleHandleW(nullptr)))
      return nullptr;
   IDirect3DDevice9* const device = *global;
   MEMORY_BASIC_INFORMATION info;
   if (!device || VirtualQuery(device, &info, sizeof(info)) != sizeof(info) || info.State != MEM_COMMIT || (info.Protect & (PAGE_READWRITE | PAGE_READONLY | PAGE_EXECUTE_READWRITE)) == 0)
      return nullptr;
   void* const* const vtable = *reinterpret_cast<void* const* const*>(device);
   return IsInModule(vtable, d3d9) && IsInModule(vtable[SLOT_SET_RENDER_STATE], d3d9) && IsInModule(vtable[SLOT_SET_PIXEL_SHADER_CONSTANT_F], d3d9) ? device : nullptr;
}
} // namespace

bool Install()
{
   IDirect3DDevice9* const device = GetGameDevice();
   if (!device)
      return false;
   void* const* const vtable = *reinterpret_cast<void* const* const*>(device);
   // A state block's Apply: one block's vtable has the method all of them run
   Microsoft::WRL::ComPtr<IDirect3DStateBlock9> state_block;
   if (FAILED(device->CreateStateBlock(D3DSBT_PIXELSTATE, &state_block)))
      return false;
   void* const apply = (*reinterpret_cast<void* const* const*>(state_block.Get()))[STATE_BLOCK_SLOT_APPLY];

   const auto hook = [](void* address, const char* name, auto* detour, auto*& original) {
      return Luma::Hooks::Hook{.target = Luma::Hooks::AddressTarget{address, name}, .detour = reinterpret_cast<void*>(detour), .original = reinterpret_cast<void**>(&original)};
   };
   const Luma::Hooks::Hook hooks[] = {
      hook(vtable[SLOT_RESET], "IDirect3DDevice9::Reset", &Reset, original_reset),
      hook(vtable[SLOT_BEGIN_STATE_BLOCK], "IDirect3DDevice9::BeginStateBlock", &BeginStateBlock, original_begin_state_block),
      hook(vtable[SLOT_END_STATE_BLOCK], "IDirect3DDevice9::EndStateBlock", &EndStateBlock, original_end_state_block),
      hook(apply, "IDirect3DStateBlock9::Apply", &StateBlockApply, original_state_block_apply),
      hook(vtable[SLOT_SET_RENDER_STATE], "IDirect3DDevice9::SetRenderState", &SetRenderState, original_set_render_state),
      hook(vtable[SLOT_SET_TEXTURE], "IDirect3DDevice9::SetTexture", &SetTexture, original_set_texture),
      hook(vtable[SLOT_SET_SAMPLER_STATE], "IDirect3DDevice9::SetSamplerState", &SetSamplerState, original_set_sampler_state),
      hook(vtable[SLOT_SET_VERTEX_SHADER], "IDirect3DDevice9::SetVertexShader", &SetVertexShader, original_set_vertex_shader),
      hook(vtable[SLOT_SET_PIXEL_SHADER], "IDirect3DDevice9::SetPixelShader", &SetPixelShader, original_set_pixel_shader),
      hook(vtable[SLOT_SET_VERTEX_SHADER_CONSTANT_F], "IDirect3DDevice9::SetVertexShaderConstantF", &SetVertexShaderConstantF, original_set_vs_constant_f),
      hook(vtable[SLOT_SET_PIXEL_SHADER_CONSTANT_F], "IDirect3DDevice9::SetPixelShaderConstantF", &SetPixelShaderConstantF, original_set_ps_constant_f),
   };
   Luma::Hooks::Declare(hooks);
   installed = std::ranges::all_of(hooks, [](const Luma::Hooks::Hook& entry) { return *entry.original != nullptr; });
   return installed;
}

void EndFrame()
{
#if DEVELOPMENT
   last_counts = std::exchange(counts, {});
#endif
   shadow.Invalidate();
}

#if DEVELOPMENT
Totals GetTotals()
{
   Totals totals;
   for (const Totals& method : last_counts)
   {
      totals.forwarded += method.forwarded;
      totals.dropped += method.dropped;
   }
   return totals;
}

void RegisterCounters()
{
   constexpr const char* NAMES[size_t(Method::Count)][2] = {
      {"d3d9.render_state.forwarded", "d3d9.render_state.dropped"},
      {"d3d9.sampler_state.forwarded", "d3d9.sampler_state.dropped"},
      {"d3d9.texture.forwarded", "d3d9.texture.dropped"},
      {"d3d9.vertex_shader.forwarded", "d3d9.vertex_shader.dropped"},
      {"d3d9.pixel_shader.forwarded", "d3d9.pixel_shader.dropped"},
      {"d3d9.vs_constants.forwarded", "d3d9.vs_constants.dropped"},
      {"d3d9.ps_constants.forwarded", "d3d9.ps_constants.dropped"},
   };
   for (size_t method = 0; method < size_t(Method::Count); method++)
   {
      Luma::Trace::RegisterCounter(NAMES[method][0], &last_counts[method].forwarded);
      Luma::Trace::RegisterCounter(NAMES[method][1], &last_counts[method].dropped);
   }
}
#endif
} // namespace D3D9StateFilter
