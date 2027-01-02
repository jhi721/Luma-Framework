#include "Upscaler.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <bitset>
#include <cstdint>
#include <format>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Draw/D3D12/D3D12ResourcePasses.hpp"
#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/Shaders.hpp"
#include "TaaLogic.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;

namespace Valhalla::Upscaler {
namespace {
namespace DB = Resources::Database;
namespace SR = Effects::SR;
namespace Format = Utils::Format::DXGI;
using Draw::D3D12::BoundTargets;
using Draw::D3D12::PassTarget;
using Draw::D3D12::PassTexture;
using Game::DrawResult;
using Game::D3D12::Call;
using TaaLogic::Answer;
using TaaLogic::Constants;
using TaaLogic::Frame;
using TaaLogic::Refusal;
using Texture = DB::D3D12::Texture;

constexpr UINT TAA_SPACE = 2;
constexpr UINT VIEW_SPACE = 1;
constexpr uint64_t COPY_VS = "Copy_VS"_h;
constexpr uint64_t INPUTS_PS = "ACV_UpscalerInputsPS"_h;
constexpr uint64_t ENCODE_PS = "ACV_UpscalerEncodePS"_h;
constexpr uint64_t DITHER = "acv_dither"_h;
constexpr uint64_t REACTIVE = "acv_reactive"_h; // Not Sr::REACTIVE, which DLSS would read
constexpr std::array<std::string_view, 4> INPUTS = {"acv_taa_color", "acv_taa_motion", "acv_taa_depth", "acv_taa_responsive"}; // t0 to t3
constexpr std::array<uint64_t, 7> TEXTURES = {DB::Sr::COLOR, DB::Sr::OUTPUT, DB::Sr::EXPOSURE, DB::Scene::DEPTH, DB::Scene::MOTION_VECTORS, REACTIVE, DITHER};

// Luma's textures rest in it between passes. The upscaler's output rests in UNORDERED_ACCESS.
constexpr D3D12_RESOURCE_STATES READABLE = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES RENDER_TARGET = D3D12_RESOURCE_STATE_RENDER_TARGET;
constexpr D3D12_RESOURCE_STATES WRITABLE = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;

// The game can record the TAA on another thread in each frame, and the presenting thread releases the textures
struct State
{
   std::mutex mutex; // Before any of Core's. Guards the rest.
   TaaLogic::Latch latch;
   TaaLogic::DitherStamp dither;
   uint64_t present = 0;
   std::optional<bool> is_hdr; // The swapchain, none before the first present
   bool has_textures = false;
#if DEVELOPMENT
   std::bitset<size_t(Refusal::Count)> logged_refusals;
   std::bitset<size_t(Answer::Count)> logged_answers;
   std::vector<uint32_t> logged_shaders;
   bool logged_depth = false;
   bool logged_taa_root = false;
   bool logged_dither_root = false;
#endif
};

State state;
// What draws read without the mutex: with both off there's nothing to do. Written with it.
std::atomic<SR::Type> provider = SR::Type::None; // At the last present
std::atomic<bool> is_frame_drawn = false; // By Luma: its other draws are skipped also when the upscaler just went

std::atomic<uint32_t> drawn_frames = 0;
std::atomic<uint32_t> refused_frames = 0;
std::atomic<uint32_t> resets = 0;
std::atomic<uint32_t> dithered_frames = 0;
std::atomic<uint32_t> placeholder_frames = 0;

float mip_bias = 0.f;

const std::array SETTINGS = {
   Settings::Setting{
      .key = "MipBias",
      .label = "Mip Bias",
      .tooltip = "Sharper textures on objects at a distance or an angle, with DLSS, FSR and Luma TAA.\n0 is the game's look. Lower values can shimmer in motion.",
      .category = "Anti-Aliasing",
      .default_value = 0.f,
      .range = Settings::Range{-1.f, 0.f},
      .format = "%.2f",
      .source = Settings::Sources::Binding{&mip_bias},
      .live = true,
   },
};

// ---- Textures ----

struct Target
{
   ID3D12Resource* resource = nullptr;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // The view's
   uint2 size;
};

uint2 GetSize(ID3D12Resource* resource)
{
   const D3D12_RESOURCE_DESC desc = resource->GetDesc();
   return {uint32_t(desc.Width), desc.Height};
}

Target GetTarget(D3D12_CPU_DESCRIPTOR_HANDLE view)
{
   const auto descriptor = view.ptr ? Resources::Descriptors::D3D12::Read(view) : std::nullopt;
   if (!descriptor || !descriptor->resource)
      return {};
   Target target = {.resource = descriptor->resource, .size = GetSize(descriptor->resource)};
   if (descriptor->has_desc)
      target.format = descriptor->desc.render_target.Format;
   if (target.format == DXGI_FORMAT_UNKNOWN)
      target.format = Format::GetDefaultTyped(target.resource->GetDesc().Format);
   return target;
}

// What the game's pixel shader reads at this draw, so a pixel pass can without a barrier. Nothing else can.
PassTexture Read(ID3D12Resource* resource)
{
   return resource ? PassTexture{.resource = resource, .format = Format::GetDefaultTyped(resource->GetDesc().Format), .mips = 1} : PassTexture{};
}

bool Retain(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource)
{
   Hooks::Lifetime::D3D12::RetainedObject retained;
   Hooks::Lifetime::D3D12::Replace(retained, ComPtr<IUnknown>(resource));
   return Hooks::Lifetime::D3D12::Reference(command_list, retained) != nullptr;
}

// Made again when the size or format changes, and kept alive by the list. With the mutex locked.
std::optional<Texture> GetTexture(const Call& call, uint64_t name, uint2 size, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
   D3D12_RESOURCE_STATES rest = READABLE)
{
   // Not GetTexture at once: that drops the entry's tag
   std::optional<Texture> texture = DB::FindTexture(call.device, name);
   if (!texture || !texture->resource || GetSize(texture->resource.Get()) != size || texture->resource->GetDesc().Format != format)
      texture = DB::GetTexture(call.device, name, size.x, size.y, format, flags, rest);
   if (!texture || !texture->resource)
      return std::nullopt;
   state.has_textures = true;
   if (!Retain(call.command_list, texture->resource.Get()))
      return std::nullopt;
   return texture;
}

// Of Luma's textures only, up to 4
void Transition(ID3D12GraphicsCommandList* command_list, std::initializer_list<const Texture*> textures, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
   std::array<D3D12_RESOURCE_BARRIER, 4> barriers;
   UINT count = 0;
   for (const Texture* texture : textures)
      barriers[count++] = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {texture->resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};
   Hooks::Scope::Guard scope;
   command_list->ResourceBarrier(count, barriers.data());
}

#if DEVELOPMENT
// Core doesn't put back graphics root constants after a pass of Luma's: the game's own draw after a failed one would miss them
void LogRootConstants(const Call& call, std::string_view name)
{
   namespace Pipelines = Shaders::Database::D3D12;
   const Pipelines::Pipeline* const pipeline = call.pipeline ? Pipelines::FindPipeline(call.pipeline) : nullptr;
   const Pipelines::RootLayout* const layout = pipeline ? pipeline->root_layout : nullptr;
   if (!layout)
   {
      Log::Info("[Valhalla upscaler] {}: unknown root signature", name);
      return;
   }
   std::string constants;
   for (size_t i = 0; i < layout->parameters.size(); i++)
   {
      const Pipelines::RootParameter& parameter = layout->parameters[i];
      if (parameter.type == D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS)
         constants += std::format(", parameter {}: {} of b{} space{}", i, parameter.constant_count, parameter.shader_register, parameter.space);
   }
   Log::Info("[Valhalla upscaler] {}: {} root parameters, root constants{}", name, layout->parameters.size(), constants.empty() ? ": none" : constants);
}
#endif

// ---- The TAA ----

// What a frame needs from the game and the dither blend
struct Inputs
{
   std::array<ID3D12Resource*, INPUTS.size()> textures = {}; // Held by the database until the present
   BoundTargets bound;
   std::array<Target, 3> targets; // Output, history, mask
   ID3D12Resource* dither = nullptr; // Null without one
   TaaLogic::MotionInput motion;
   bool is_pq = false;
};

// False: nothing of the game's was written
bool DrawFrame(const Call& call, const Frame& frame, const Inputs& inputs, SR::Type type)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const uint2 size = inputs.targets[0].size;
   const Camera camera = {.jitter_pixels = {frame.jitter[0], frame.jitter[1]}, .vert_fov = frame.vertical_fov, .near_plane = frame.near_plane, .far_plane = frame.far_plane};
   call.device_data->SetRenderResolution(size, &camera); // First: it drops the textures of another size
   const auto color = GetTexture(call, DB::Sr::COLOR, size, DXGI_FORMAT_R16G16B16A16_FLOAT);
   const auto motion = GetTexture(call, DB::Scene::MOTION_VECTORS, size, DXGI_FORMAT_R16G16_FLOAT);
   const auto depth = GetTexture(call, DB::Scene::DEPTH, size, DXGI_FORMAT_R32_FLOAT);
   const auto reactive = GetTexture(call, REACTIVE, size, DXGI_FORMAT_R8_UNORM);
   const auto output = GetTexture(call, DB::Sr::OUTPUT, size, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, WRITABLE);
   const auto exposure = GetTexture(call, DB::Sr::EXPOSURE, {1, 1}, DXGI_FORMAT_R32_FLOAT);
   if (!color || !motion || !depth || !reactive || !output || !exposure)
      return false;

   Transition(list, {&*exposure}, READABLE, RENDER_TARGET);
   {
      // The image is exposed and tonemapped already
      constexpr std::array<float, 4> EXPOSURE = {1.f, 1.f, 1.f, 1.f};
      Hooks::Scope::Guard scope;
      list->ClearRenderTargetView(exposure->rtv, EXPOSURE.data(), 0, nullptr);
   }
   Transition(list, {&*exposure}, RENDER_TARGET, READABLE);

   const std::array<PassTexture, 5> sources = {Read(inputs.textures[0]), inputs.motion.has_vectors ? Read(inputs.textures[1]) : PassTexture{}, Read(inputs.textures[2]), Read(inputs.textures[3]), Read(inputs.dither)};
   const std::array<PassTarget, 3> more_inputs = {PassTarget{.texture = {.resource = motion->resource.Get()}}, PassTarget{.texture = {.resource = depth->resource.Get()}}, PassTarget{.texture = {.resource = reactive->resource.Get()}}};
   const auto input_constants = std::bit_cast<std::array<uint32_t, 24>>(frame.inputs);
   Transition(list, {&*color, &*motion, &*depth, &*reactive}, READABLE, RENDER_TARGET);
   const bool has_inputs = Draw::D3D12::DrawResources(list, {.name = "Upscaler inputs", .vertex_shader = COPY_VS, .pixel_shader = INPUTS_PS, .inputs = {.sources = sources, .constants = input_constants}, .target = {.texture = {.resource = color->resource.Get()}}, .more_targets = more_inputs, .viewport_size = size});
   Transition(list, {&*color, &*motion, &*depth, &*reactive}, RENDER_TARGET, READABLE);
   if (!has_inputs)
      return false;

   DB::TagResource(list, DB::Sr::COLOR);
   DB::TagResource(list, DB::Sr::OUTPUT);
   DB::TagResource(list, DB::Sr::EXPOSURE);
   DB::TagResource(list, DB::Scene::DEPTH);
   DB::TagResource(list, DB::Scene::MOTION_VECTORS);
   if (type != SR::Type::Dlss)
      DB::TagResource(list, DB::Sr::REACTIVE, reactive->resource.Get(), READABLE);
   const bool reset = TaaLogic::NeedsReset(state.latch, frame, inputs.motion.is_placeholder, inputs.is_pq, output->created);
   const bool is_upscaled = SR::Draw(list, {.output_size = size, .render_size = size, .reset = reset});
   {
      // It leaves the targets and viewports as the upscaler set them
      Hooks::Scope::Guard scope;
      Draw::D3D12::Restore(list);
   }
   if (!is_upscaled)
      return false;

   const PassTexture upscaled = {.resource = output->resource.Get()};
   const auto get_target = [&](size_t i) { return PassTarget{.texture = {.format = inputs.targets[i].format}, .handle = inputs.bound.render_targets[i]}; };
   const std::array<PassTarget, 2> more_targets = {get_target(1), get_target(2)};
   const auto encode_constants = std::bit_cast<std::array<uint32_t, 4>>(frame.encode);
   Transition(list, {&*output}, WRITABLE, READABLE);
   const bool is_encoded = Draw::D3D12::DrawResources(list, {.name = "Upscaler encode", .vertex_shader = COPY_VS, .pixel_shader = ENCODE_PS, .inputs = {.sources = {&upscaled, 1}, .constants = encode_constants}, .target = get_target(0), .more_targets = more_targets, .viewport_size = size});
   Transition(list, {&*output}, READABLE, WRITABLE);
   if (is_encoded)
   {
      drawn_frames++;
      resets += reset;
      dithered_frames += inputs.dither != nullptr;
      placeholder_frames += inputs.motion.is_placeholder;
   }
   return is_encoded;
}

// With the mutex locked, at the first draw of a frame
Refusal DecideFrame(const Call& call, const std::optional<Constants>& constants, Inputs& inputs)
{
   ID3D12GraphicsCommandList* const list = call.command_list;
   const SR::Type type = provider.load(std::memory_order_relaxed);
   TaaLogic::Moment moment = {.list = list, .present = state.present};
   if (constants)
      moment.counter = TaaLogic::GetCounter(*constants);
   const bool has_dither = state.dither.Take(moment); // Also when the game draws this frame: it's nobody else's
   const TaaLogic::Variant variant = TaaLogic::GetVariant(call.hashes[size_t(ShaderStage::Pixel)]);
   if (type != SR::Type::None && constants)
   {
      for (size_t i = 0; i < INPUTS.size(); i++)
      {
         if (i == 1 && !TaaLogic::ReadsMotionVectors(variant))
            continue;
         inputs.textures[i] = DB::TagBoundSRV(list, ShaderStage::Pixel, UINT(i), Utils::Hash::Name(INPUTS[i]), DB::Tag::Reference, std::nullopt, TAA_SPACE);
      }
   }
   TaaLogic::Bindings bindings = {.variant = variant, .has_upscaler = type != SR::Type::None, .is_direct_list = list->GetType() == D3D12_COMMAND_LIST_TYPE_DIRECT, .has_constants = constants.has_value(), .output_size = inputs.targets[0].size, .has_color = inputs.textures[0] != nullptr, .has_motion = inputs.textures[1] != nullptr, .has_depth = inputs.textures[2] != nullptr};
   std::ranges::transform(inputs.targets, bindings.has_targets.begin(), [](const Target& target) { return target.resource != nullptr; });
   if (const Refusal refusal = TaaLogic::Check(bindings, constants.value_or(Constants{})); refusal != Refusal::None)
      return refusal;

   const Target& output = inputs.targets[0];
   const Format::Encoding encoding = Format::GetEncoding(output.format);
   const DXGI_FORMAT family = Format::GetTypeless(output.format);
   inputs.is_pq = TaaLogic::IsPq(family == DXGI_FORMAT_R8G8B8A8_TYPELESS || family == DXGI_FORMAT_B8G8R8A8_TYPELESS, encoding == Format::Encoding::SFloat || encoding == Format::Encoding::UFloat, state.is_hdr);
   inputs.motion = TaaLogic::GetMotionInput(inputs.textures[1] ? std::optional(GetSize(inputs.textures[1])) : std::nullopt, GetSize(inputs.textures[0]));
   if (has_dither)
   {
      const auto dither = DB::FindTexture(call.device, DITHER);
      if (dither && dither->resource && GetSize(dither->resource.Get()) == output.size && Retain(list, dither->resource.Get()))
         inputs.dither = dither->resource.Get();
   }

   const std::optional<Frame> frame = TaaLogic::MakeFrame(*constants, inputs.motion.has_vectors, inputs.is_pq);
   if (!frame)
      return Refusal::BadCamera;
   if (!DrawFrame(call, *frame, inputs, type))
      return Refusal::Failed;
   state.latch.Finish(*frame, inputs.is_pq);
   return Refusal::None;
}

std::optional<Constants> ReadConstants(ID3D12GraphicsCommandList* command_list)
{
   Constants constants;
   if (!DB::ReadBoundCBuffer(command_list, ShaderStage::Pixel, 0, std::as_writable_bytes(std::span(constants.taa)), TAA_SPACE) ||
      !DB::ReadBoundCBuffer(command_list, ShaderStage::Pixel, 0, std::as_writable_bytes(std::span(constants.view)), VIEW_SPACE))
      return std::nullopt;
   return constants;
}

// Whether a draw can write it: the game's own, after Luma's, would then test against what Luma's left
bool IsWritable(D3D12_CPU_DESCRIPTOR_HANDLE depth)
{
   if (!depth.ptr)
      return false;
   const auto descriptor = Resources::Descriptors::D3D12::Read(depth);
   constexpr UINT READ_ONLY = D3D12_DSV_FLAG_READ_ONLY_DEPTH | D3D12_DSV_FLAG_READ_ONLY_STENCIL;
   return !descriptor || !descriptor->has_desc || (UINT(descriptor->desc.depth_stencil.Flags) & READ_ONLY) != READ_ONLY;
}
} // namespace

DrawResult OnTaa(const Call& call)
{
   if (provider.load(std::memory_order_relaxed) == SR::Type::None && !is_frame_drawn.load(std::memory_order_relaxed))
      return DrawResult::None;
   if (!call.draw || !call.device || !call.device_data)
      return DrawResult::None;

   std::scoped_lock lock(state.mutex);
#if DEVELOPMENT
   if (!std::exchange(state.logged_taa_root, true))
      LogRootConstants(call, "TAA");
#endif
   ID3D12GraphicsCommandList* const list = call.command_list;
   const std::optional<Constants> constants = ReadConstants(list);
   Inputs inputs = {.bound = Draw::D3D12::GetBoundTargets(list)};
   for (size_t i = 0; i < std::min<size_t>(inputs.targets.size(), inputs.bound.render_target_count); i++)
      inputs.targets[i] = GetTarget(inputs.bound.render_targets[i]);

   TaaLogic::Key key = {.list = list, .output = inputs.targets[0].resource, .present = state.present};
   if (constants)
      std::copy_n(constants->taa[3].begin(), key.jitter_and_seed.size(), key.jitter_and_seed.begin());
   const Answer answer = state.latch.Ask(key);
   if (answer == Answer::Decide)
   {
      const Refusal refusal = DecideFrame(call, constants, inputs);
      is_frame_drawn.store(state.latch.IsDrawn(), std::memory_order_relaxed);
      if (refusal == Refusal::None)
         return DrawResult::Replaced;
      if (refusal != Refusal::NoUpscaler)
         refused_frames++;
#if DEVELOPMENT
      if (!state.logged_refusals[size_t(refusal)])
      {
         state.logged_refusals[size_t(refusal)] = true;
         Log::Info("[Valhalla upscaler] Left a frame to the game's TAA, 0x{:08X}: {}", call.hashes[size_t(ShaderStage::Pixel)], TaaLogic::REFUSAL_NAMES[size_t(refusal)]);
      }
#endif
      return DrawResult::None;
   }
#if DEVELOPMENT
   if ((answer == Answer::OtherList || answer == Answer::OtherOutput) && !state.logged_answers[size_t(answer)])
   {
      state.logged_answers[size_t(answer)] = true;
      Log::Warning("[Valhalla upscaler] The frame's TAA also draws {}: left to the game", answer == Answer::OtherList ? "on another command list" : "into another output");
   }
#endif
   return answer == Answer::Skip ? DrawResult::Skip : DrawResult::None;
}

DrawResult OnDitherBlend(const Call& call)
{
   if (provider.load(std::memory_order_relaxed) == SR::Type::None || !call.draw || !call.device)
      return DrawResult::None;
   ID3D12GraphicsCommandList* const list = call.command_list;
   if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT)
      return DrawResult::None;
   const BoundTargets bound = Draw::D3D12::GetBoundTargets(list);
   const Target target = GetTarget(bound.render_targets[0]);
   if (bound.render_target_count != 1 || !target.resource)
      return DrawResult::None;

   std::scoped_lock lock(state.mutex);
   if (provider.load(std::memory_order_relaxed) == SR::Type::None) // Its textures may have just been released
      return DrawResult::None;
#if DEVELOPMENT
   if (!std::exchange(state.logged_dither_root, true))
      LogRootConstants(call, "Dither blend");
#endif
   if (IsWritable(bound.depth))
   {
#if DEVELOPMENT
      if (!std::exchange(state.logged_depth, true))
         Log::Warning("[Valhalla upscaler] The dither blend can write a depth: not copied");
#endif
      return DrawResult::None;
   }
   const auto dither = GetTexture(call, DITHER, target.size, target.format); // The format of the game's pipeline
   if (!dither)
      return DrawResult::None;
   TaaLogic::Moment moment = {.list = list, .present = state.present};
   if (uint32_t counter = 0; DB::ReadBoundCBuffer(list, ShaderStage::Pixel, 0, std::as_writable_bytes(std::span(&counter, 1)), VIEW_SPACE))
      moment.counter = counter;
   const bool is_first = state.dither.Draw(moment);

   Transition(list, {&*dither}, READABLE, RENDER_TARGET);
   {
      Hooks::Scope::Guard scope;
      if (is_first || dither->created)
      {
         constexpr std::array<float, 4> EMPTY = {};
         list->ClearRenderTargetView(dither->rtv, EMPTY.data(), 0, nullptr);
      }
      list->OMSetRenderTargets(1, &dither->rtv, FALSE, bound.depth.ptr ? &bound.depth : nullptr);
      Draw::RunOriginal(call);
      Draw::D3D12::Restore(list);
   }
   Transition(list, {&*dither}, RENDER_TARGET, READABLE);
   return DrawResult::None;
}

DrawResult OnOtherTaa([[maybe_unused]] const Call& call)
{
   if (provider.load(std::memory_order_relaxed) == SR::Type::None)
      return DrawResult::None;
   std::scoped_lock lock(state.mutex);
   state.latch.Interrupt();
#if DEVELOPMENT
   const uint32_t hash = call.hashes[size_t(call.dispatch ? ShaderStage::Compute : ShaderStage::Pixel)];
   if (!std::ranges::contains(state.logged_shaders, hash))
   {
      state.logged_shaders.push_back(hash);
      Log::Info("[Valhalla upscaler] The game resolves with 0x{:08X}, which Luma leaves alone", hash);
   }
#endif
   return DrawResult::None;
}

void OnInitDevice(DeviceData& data)
{
   Resources::Samplers::SetLodBias(data.device, 0.f); // Core's own would be the upscalers', whatever the game draws
}

void OnPresent(DeviceData& data, IDXGISwapChain* swapchain)
{
   auto* const* const device = std::get_if<ID3D12Device*>(&data.device);
   if (!device || !*device || !swapchain)
      return;
   const SR::Type type = Settings::IsEnabled() && SR::IsActive() ? SR::GetActiveType(*device) : SR::Type::None;
   // Intel advises against one at native resolution
   Resources::Samplers::SetLodBias(data.device, type != SR::Type::None && type != SR::Type::XeSS ? mip_bias : 0.f);
   DXGI_SWAP_CHAIN_DESC desc = {};
   const bool has_desc = SUCCEEDED(swapchain->GetDesc(&desc));
   // scRGB or HDR10
   const bool is_hdr = desc.BufferDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || Display::Swapchain::DXGI::GetColorSpace(swapchain) == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;

   std::scoped_lock lock(state.mutex);
   state.present++;
   if (has_desc)
      state.is_hdr = is_hdr;
   provider.store(type, std::memory_order_relaxed);
   // The lists that use them keep them until they have executed
   if (type == SR::Type::None && std::exchange(state.has_textures, false))
   {
      for (const uint64_t name : TEXTURES)
         Resources::Allocator::D3D12::Release(*device, name);
   }
}

void Register()
{
   Settings::Register(SETTINGS);
   constexpr std::string_view FILE = "Luma_ACV_Upscaler.hlsl";
   Shaders::Files::AddCustom({.name = "ACV_UpscalerInputsPS", .file = FILE, .target = "ps_5_0", .entry = "inputs_ps"});
   Shaders::Files::AddCustom({.name = "ACV_UpscalerEncodePS", .file = FILE, .target = "ps_5_0", .entry = "encode_ps"});
   for (const std::string_view name : INPUTS)
      DB::RegisterRuntimeTexture(name);
   DB::RegisterRuntimeTexture("acv_dither", DB::Invalidation::None);
   DB::RegisterRuntimeTexture("acv_reactive", DB::Invalidation::None);
   Trace::RegisterCounter("sr.drawn", &drawn_frames);
   Trace::RegisterCounter("sr.refused", &refused_frames);
   Trace::RegisterCounter("sr.reset", &resets);
   Trace::RegisterCounter("sr.dither_used", &dithered_frames);
   Trace::RegisterCounter("sr.placeholder", &placeholder_frames);
}
} // namespace Valhalla::Upscaler
