#include "Effects.hpp"

#include <array>
#include <atomic>
#include <fstream>
#include <iterator>
#include <limits>
#include <vector>

#include "Luma.hpp"
#include "EffectCases.hpp"
#include "Effects/RCAS/D3D11/D3D11Rcas.hpp"
#include "Effects/RCAS/Vulkan/VulkanRcas.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/Shaders.hpp"
#include "System/Modules.hpp"

// Runs the same effect with the same settings on the app's D3D11 device and in place of its Vulkan calls
using namespace Luma;
using Game::DrawResult;
using Resources::Database::Vulkan::Image;
namespace Bloom = Effects::Bloom;
namespace RCAS = Effects::RCAS;
namespace SMAA = Effects::SMAA;
namespace XeGTAO = Effects::XeGTAO;

namespace {
std::array<uint32_t, 1> draw_hash, dispatch_hash;
std::atomic<ID3D11Device*> d3d11_device = nullptr;
std::atomic<VkDevice> vulkan_device = VK_NULL_HANDLE;
EffectCase current = EffectCase::Off;
int draws = 0, dispatches = 0;
int result = -1; // Of the effect in the frame, -1 if its call never came

// ---- The two APIs' calls ----

struct D3D11Effects
{
   using Input = ID3D11ShaderResourceView*;

   Input Get(EffectBinding binding) const { return frame.inputs[binding]; }

   Input GetPredication() const { return Get(DEPTH); }

   bool Rcas(float sharpness, float peak) const { return RCAS::D3D11::Draw(frame.context, Get(SOURCE), frame.target, sharpness, peak); }

   bool Smaa(Input source, const SMAA::Options& options, Input edge_source = {}, Input predication = {}) const
   {
      return SMAA::D3D11::Draw(frame.context, source, frame.target, options, edge_source, predication);
   }

   bool T2x(Input source, float subsample, bool history_valid) const { return SMAA::D3D11::DrawT2x(frame.context, source, frame.target, {Get(VELOCITY), subsample, history_valid}); }

   bool DrawBloom(const Bloom::Params& params) const { return Bloom::D3D11::Draw(frame.context, Get(SOURCE), frame.target, params); }

   bool Pyramid(const Bloom::Params& params) const
   {
      Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pyramid;
      return Bloom::D3D11::GeneratePyramid(frame.context, Get(SOURCE), &pyramid, params) && Draw::D3D11::Scale(frame.context, pyramid.Get(), frame.target);
   }

   bool Ao(const XeGTAO::Params& params, Input normals, const XeGTAO::Temporal* temporal = nullptr, Input motion_vectors = {}) const
   {
      return XeGTAO::D3D11::Draw(frame.context, Get(DEPTH), frame.ao, params, normals, temporal, motion_vectors);
   }

   const D3D11Frame& frame;
};

struct VulkanEffects
{
   using Input = Image;

   Input Get(EffectBinding binding) const { return Resources::Database::Vulkan::FindBoundImage(commands, stage, 0, binding); }

   Input GetPredication() const { return Resources::Database::Vulkan::FindBoundDepth(commands); }

   Image GetTarget() const { return Resources::Database::Vulkan::FindBoundTarget(commands, 0); }

   bool Rcas(float sharpness, float peak) const { return RCAS::Vulkan::Draw(commands, Get(SOURCE), GetTarget(), sharpness, peak); }

   bool Smaa(const Input& source, const SMAA::Options& options, const Input& edge_source = {}, const Input& predication = {}) const
   {
      return SMAA::Vulkan::Draw(commands, source, GetTarget(), options, edge_source, predication);
   }

   bool T2x(const Input& source, float subsample, bool history_valid) const
   {
      return SMAA::Vulkan::DrawT2x(commands, source, GetTarget(), {Get(VELOCITY), subsample, history_valid});
   }

   bool DrawBloom(const Bloom::Params& params) const
   {
      return Bloom::Vulkan::Draw(commands, Get(SOURCE), GetTarget(), params, {.constants = std::as_bytes(std::span(PREFILTER)), .constants_register = 4});
   }

   bool Pyramid(const Bloom::Params& params) const
   {
      Image pyramid;
      return Bloom::Vulkan::GeneratePyramid(commands, Get(SOURCE), pyramid, params) && Draw::Vulkan::Scale(commands, pyramid, GetTarget());
   }

   bool Ao(const XeGTAO::Params& params, const Input& normals, const XeGTAO::Temporal* temporal = nullptr, const Input& motion_vectors = {}) const
   {
      return XeGTAO::Vulkan::Draw(commands, Get(DEPTH), Get(AO), params, normals, temporal, motion_vectors);
   }

   VkCommandBuffer commands;
   ShaderStage stage;
};

// ---- The cases ----

template <typename Api>
bool RunDraw(const Api& api, EffectCase effect)
{
   using Input = Api::Input;
   constexpr std::array SIGMAS = {1.f, 2.f, 3.f};
   switch (effect)
   {
   case EffectCase::Rcas: return api.Rcas(0.75f, 1.f);
   case EffectCase::RcasHdr: return api.Rcas(1.f, 8.f);
   case EffectCase::RcasNone: return api.Rcas(0.f, 1.f);
   case EffectCase::Smaa: return api.Smaa(api.Get(SOURCE), {});
   case EffectCase::SmaaSharpU: return api.Smaa(api.Get(SOURCE), {.area_texture = SMAA::AreaTexture::SharpU});
   case EffectCase::SmaaLuma: return api.Smaa(api.Get(ENCODED), {.edge_detection = SMAA::EdgeDetection::Luma, .gamma_encoded = true});
   case EffectCase::SmaaInputs: return api.Smaa(api.Get(SOURCE), {}, api.Get(ENCODED), api.GetPredication());
   case EffectCase::SmaaMissing: return api.Smaa(Input(), {});
   case EffectCase::SmaaWrongSize: return api.Smaa(api.Get(SMALL), {});
   // Two sources take turns: the resolve has a history to blend
   case EffectCase::T2xFirst: return api.T2x(api.Get(SOURCE), 1.f, true);
   case EffectCase::T2xSecond: return api.T2x(api.Get(ENCODED), 2.f, true);
   case EffectCase::T2xThird: return api.T2x(api.Get(SOURCE), 1.f, true);
   case EffectCase::T2xCut: return api.T2x(api.Get(ENCODED), 2.f, false);
   case EffectCase::Bloom: return api.DrawBloom({});
   case EffectCase::BloomOptions:
      return api.DrawBloom({.mip_count = 9, .sigmas = SIGMAS, .threshold = 2.f, .soft_knee = 0.5f, .karis = true, .filter_radius = 1.5f, .scatter = 0.7f, .scale = 1.f, .intensity = 0.25f, .lerp = true});
   case EffectCase::BloomPrefilter: return api.DrawBloom({.prefilter_shader = "EffectsTest_Prefilter"_h});
   case EffectCase::BloomPyramid: return api.Pyramid({.output_level = 1});
   case EffectCase::BloomWrong: return api.DrawBloom({.threshold = std::numeric_limits<float>::quiet_NaN()});
   case EffectCase::Last: return api.Rcas(0.75f, 1.f) && api.DrawBloom({}) && api.Smaa(api.Get(SOURCE), {});
   default: return false;
   }
}

template <typename Api>
bool RunDispatch(const Api& api, EffectCase effect, uint32_t width, uint32_t height)
{
   using Input = Api::Input;
   XeGTAO::Params params = {.width = width, .height = height, .clip_near = 0.1f, .clip_far = 100.f};
   params.SetFov(1.f, float(width) / float(height));
   switch (effect)
   {
   case EffectCase::AoReversed: params.reversed_depth = true; break;
   case EffectCase::AoLinear:
      params.depth_unpack = XeGTAO::DepthUnpack::Linear;
      params.effect_radius = 0.1f;
      break;
   case EffectCase::AoNormals: params.denoise_passes = 0; break;
   case EffectCase::AoGtvbao:
      params.mode = XeGTAO::Mode::GTVBAO;
      params.denoise_passes = 3;
      params.noise_index = 5;
      break;
   case EffectCase::AoGtvbaoNormals:
      params.mode = XeGTAO::Mode::GTVBAO;
      params.quality = XeGTAO::Quality::Ultra;
      params.denoise_passes = 1;
      params.gtvbao_thickness = 0.2f;
      params.near_radius_depth = 1.f;
      params.near_radius = 0.1f;
      break;
   case EffectCase::AoWrongSize: params.width++; break;
   default: break;
   }
   if (effect == EffectCase::AoHistory || effect == EffectCase::AoHistoryMotion || effect == EffectCase::AoWrongMotion)
   {
      const Input motion_vectors = effect == EffectCase::AoHistory ? Input() : api.Get(effect == EffectCase::AoHistoryMotion ? VELOCITY : SMALL);
      params.mode = effect == EffectCase::AoHistoryMotion ? XeGTAO::Mode::GTVBAO : XeGTAO::Mode::XeGTAO;
      XeGTAO::Temporal temporal = {.previous_ndc_to_view_mul = params.ndc_to_view_mul, .reset = true};
      temporal.view_to_previous[3] = 0.01f;
      temporal.view_to_previous[11] = 0.05f;
      for (; params.noise_index < 3; params.noise_index++)
      {
         if (!api.Ao(params, {}, &temporal, motion_vectors))
            return false;
         temporal.reset = false;
      }
      return true;
   }
   const bool normals = effect == EffectCase::AoNormals || effect == EffectCase::AoGtvbaoNormals;
   return api.Ao(params, normals ? api.Get(NORMALS) : Input());
}

// ---- The game's calls ----

// The second one of the frame stays the game's, with the state of the first
DrawResult OnDraw(const Game::Vulkan::Call& call)
{
   if (draws++ != 0 || IsDispatch(current))
      return DrawResult::None;
   result = RunDraw(VulkanEffects{call.command_buffer, ShaderStage::Pixel}, current);
   return result ? DrawResult::Replaced : DrawResult::None;
}

DrawResult OnDispatch(const Game::Vulkan::Call& call)
{
   if (dispatches++ != 0 || (!IsDispatch(current) && current != EffectCase::Last))
      return DrawResult::None;
   const VulkanEffects api = {call.command_buffer, ShaderStage::Compute};
   const VkExtent3D size = api.Get(AO).GetSize();
   const bool drawn = RunDispatch(api, current, size.width, size.height);
   result = drawn && result != 0;
   return drawn ? DrawResult::Replaced : DrawResult::None;
}

uint32_t HashFile(const wchar_t* name)
{
   std::ifstream file(System::Modules::GetPath(nullptr).parent_path() / name, std::ios::binary);
   const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   return Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(code.data()), code.size()});
}
} // namespace

extern "C" __declspec(dllexport) bool LumaEffectsReady()
{
   constexpr std::array NAMES = {"Copy_VS"_h, "Scale_VS"_h, "Scale_PS"_h, "RCAS_PS"_h, "SMAA_Blend_PS"_h, "SMAA_T2x_Resolve_PS"_h, "Bloom_VS"_h, "Bloom_Combine_PS"_h, "EffectsTest_Prefilter"_h,
      "XeGTAO_Resolve"_h, "GTVBAO_Normals"_h, "XeGTAO_Temporal"_h};
   for (const uint64_t name : NAMES)
   {
      if (!d3d11_device || !vulkan_device || !Resources::Database::HasShader(d3d11_device, name) || !Resources::Database::HasShader(vulkan_device, name))
         return false;
   }
   return true;
}

extern "C" __declspec(dllexport) void LumaEffectsSet(int effect)
{
   current = EffectCase(effect);
   draws = dispatches = 0;
   result = -1;
   Settings::Set(Settings::Core::ENABLED, current != EffectCase::Off);
}

// Whether the Vulkan frame's effect ran, -1 without its call
extern "C" __declspec(dllexport) int LumaEffectsResult()
{
   return result;
}

extern "C" __declspec(dllexport) bool LumaEffectsRunD3D11(const D3D11Frame* frame)
{
   const D3D11Effects api = {*frame};
   if (current == EffectCase::Last)
      return RunDraw(api, current) && RunDispatch(api, current, frame->width, frame->height);
   return IsDispatch(current) ? RunDispatch(api, current, frame->width, frame->height) : RunDraw(api, current);
}

void InitEffects()
{
   Shaders::Files::AddCustom({.name = "EffectsTest_Prefilter", .file = "Luma_EffectsTest_Prefilter.hlsl", .target = "ps_5_0", .entry = "bloom_prefilter_ps"});
   Game::SetEvents(Game::Events{.on_init_device = [](DeviceData& data) {
      if (const auto* device = std::get_if<ID3D11Device*>(&data.device))
         d3d11_device = *device;
      else if (const auto* made = std::get_if<VkDevice>(&data.device))
         vulkan_device = *made;
   }});
   draw_hash = {HashFile(L"EffectPS.spv")};
   dispatch_hash = {HashFile(L"EffectCS.spv")};
   Game::SetEvents(Game::Vulkan::Events{.on_shader_draw = {{draw_hash, &OnDraw}, {dispatch_hash, &OnDispatch}}});
}
