// The Luma that D3DCostTest.exe measures, with the features most games' mods have: upgraded targets and samplers, draw events, and motion vectors on D3D11 or what
// Final Fantasy VII Remake tracks on D3D12
#include "Luma.hpp"
#include "Scene.hpp"

#include <algorithm>
#include <array>
#include <cwchar>
#include <iterator>

using namespace Luma;
using Game::DrawResult;
namespace MV = Effects::MotionVectors;

namespace {
constexpr std::array<uint32_t, 1> NO_SHADER = {0xFFFFFFFF}; // No draw has it: a game's passes are few among its draws

// The app's vertex shader (Scene.hlsl)
constexpr std::pair<uint32_t, uint32_t> PREVIOUS_SLOTS[] = {{0, 5}};
constexpr MV::Camera CAMERAS[] = {{.type = MV::CameraType::ViewProjection, .row = 4}};
constexpr MV::TieBreakRow TIE_BREAK_ROWS[] = {{.row = 1}};

bool AcceptSceneColor(const D3D11_RENDER_TARGET_VIEW_DESC& /*view*/, const D3D11_TEXTURE2D_DESC& texture)
{
   return texture.Width == SCENE_SIZE && texture.Height == SCENE_SIZE;
}

constexpr MV::D3D11::Config MOTION_VECTORS = {
   .layout = {.object_slot = 0, .previous_slots = PREVIOUS_SLOTS, .jitter_slot = 6, .current_position_register = 14, .previous_position_register = 15, .target_slot = 1},
   .cameras = CAMERAS,
   .tie_break_rows = TIE_BREAK_ROWS,
   .frame_camera = CAMERAS[0],
   .accept_scene_color = &AcceptSceneColor,
};

DrawResult OnDraw(const Game::D3D11::Call& call)
{
   MV::D3D11::State* const state = MV::D3D11::GetState(call.context); // Null for a deferred one
   if (!state || !state->active || !call.draw)
      return DrawResult::None;
   if (!state->scene_open)
   {
      Microsoft::WRL::ComPtr<ID3D11DepthStencilView> depth;
      call.context->OMGetRenderTargets(0, nullptr, &depth);
      if (!depth || !MV::D3D11::BeginFrame(*state, depth.Get(), {SCENE_SIZE, SCENE_SIZE}, {0.25f, -0.25f}))
         return DrawResult::None;
   }
   return MV::D3D11::DrawScene(*state, call);
}

DrawResult OnPass(const Game::D3D11::Call& /*call*/)
{
   return DrawResult::None;
}

DrawResult OnPass(const Game::D3D12::Call& /*call*/)
{
   return DrawResult::None;
}

bool IsD3D12()
{
   wchar_t api[8] = {};
   GetEnvironmentVariableW(API_VARIABLE, api, DWORD(std::size(api)));
   return wcscmp(api, L"d3d12") == 0;
}
} // namespace

// By the immediate context: the device the app has is Luma's proxy
extern "C" __declspec(dllexport) void LumaCostEndFrame(ID3D11DeviceContext* context, bool motion)
{
   if (MV::D3D11::State* const state = MV::D3D11::GetState(context))
   {
      MV::D3D11::RestoreGameShaders(*state);
      MV::D3D11::EndFrame(*state, motion);
   }
}

// Of the last ended frame
extern "C" __declspec(dllexport) void LumaCostStats(ID3D11DeviceContext* context, MotionStats* stats)
{
   const MV::D3D11::State* const state = MV::D3D11::GetState(context);
   if (!state)
      return;
   const MV::Stats& last = state->last_stats;
   *stats = {.draws = last.motion_vector_draws, .matched = last.matched};
   Microsoft::WRL::ComPtr<ID3D11Texture2D> color;
   if (state->scene_color && SUCCEEDED(state->scene_color.As(&color)))
   {
      D3D11_TEXTURE2D_DESC desc;
      color->GetDesc(&desc);
      stats->target_format = desc.Format;
   }
   static_assert(std::size(last.rejected) <= std::size(stats->rejected));
   std::ranges::copy(last.rejected, stats->rejected);
}

void Luma::Game::Init()
{
   const bool is_d3d12 = IsD3D12();
   SetInfo({.name = "Cost Test", .version = "1.0.0", .description = "What D3DCostTest.exe measures"});
   Options options = {.samplers = {.upgrade = true}, .supported_apis = {is_d3d12 ? Api::D3D12 : Api::D3D11}};
   if (is_d3d12)
   {
      options.bindings = {.static_samplers = true, .track_cbuffers = true};
      options.scaling = {.mode = Resources::Scaling::Mode::ViewportsOnly};
      options.resource_pool = {.enabled = true, .pool_default_buffers = true, .pool_streaming_textures = true};
   }
   SetOptions(options);
   Resources::Upgrade::SetRules({
      .formats = {DXGI_FORMAT_R8G8B8A8_UNORM},
      .size_filters = Resources::Upgrade::SizeFilters::CustomSize,
      .custom_sizes = {{SCENE_SIZE, SCENE_SIZE}},
   });
   if (is_d3d12)
   {
      SetEvents(D3D12::Events{.on_shader_draw = {{NO_SHADER, &OnPass}}});
      return;
   }
   Events events;
   D3D11::Events d3d11_events = {.on_shader_draw = {{NO_SHADER, &OnPass}}, .on_draw_or_dispatch = &OnDraw};
   MV::D3D11::AddEvents(events, d3d11_events, MOTION_VECTORS);
   SetEvents(events);
   SetEvents(d3d11_events);
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
