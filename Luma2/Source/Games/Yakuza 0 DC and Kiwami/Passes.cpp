#include "Passes.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <utility>

#include <wrl/client.h>

#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Shaders/Shaders.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;

namespace Passes {
namespace {
namespace DB = Resources::Database;

// Of a view of a depth, for a shader
DXGI_FORMAT GetReadFormat(DXGI_FORMAT format)
{
   switch (format)
   {
   case DXGI_FORMAT_D32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
   case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
   case DXGI_FORMAT_D24_UNORM_S8_UINT: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
   case DXGI_FORMAT_D16_UNORM: return DXGI_FORMAT_R16_UNORM;
   default: return format;
   }
}

uint2 GetSize(ID3D12Resource* resource)
{
   const D3D12_RESOURCE_DESC desc = resource->GetDesc();
   return {uint32_t(desc.Width), desc.Height};
}

ComPtr<ID3D12Device> GetDevice(ID3D12GraphicsCommandList* command_list)
{
   ComPtr<ID3D12Device> device;
   command_list->GetDevice(IID_PPV_ARGS(&device));
   return device;
}
} // namespace

// ---- The game's surfaces ----

PassTexture Surface::Read() const
{
   return {.resource = resource, .format = GetReadFormat(format), .mips = 1};
}

Surface GetSurface(D3D12_CPU_DESCRIPTOR_HANDLE view, bool resolve_mirror)
{
   namespace Descriptors = Resources::Descriptors::D3D12;
   namespace Mirrors = Resources::Mirrors::D3D12;
   if (!view.ptr)
      return {};
   const D3D12_CPU_DESCRIPTOR_HANDLE original_view = Mirrors::FindOriginalHandle(view);
   const auto descriptor = Descriptors::Read(original_view.ptr ? original_view : view);
   if (!descriptor || !descriptor->resource)
      return {};
   Surface surface = {.original = descriptor->resource, .original_id = descriptor->resource_id, .resource = descriptor->resource};
   if (original_view.ptr || resolve_mirror)
      surface.resource = Resources::Mirrors::GetEffectiveResource(surface.original);
   if (!surface.resource)
      return {};
   if (surface.resource == surface.original && descriptor->has_desc)
      surface.format = descriptor->kind == Descriptors::Kind::DepthStencil ? descriptor->desc.depth_stencil.Format : descriptor->desc.render_target.Format;
   if (surface.format == DXGI_FORMAT_UNKNOWN)
      surface.format = surface.resource->GetDesc().Format;
   surface.size = GetSize(surface.resource);
   return surface;
}

const BoundSurfaces& GetBoundSurfaces(ID3D12GraphicsCommandList* command_list)
{
   thread_local BoundSurfaces bound;
   const Luma::Draw::D3D12::BoundTargets targets = Luma::Draw::D3D12::GetBoundTargets(command_list);
   if (targets.serial == 0 || targets.serial != bound.targets.serial)
   {
      bound.targets = targets;
      bound.color = targets.render_target_count ? GetSurface(targets.render_targets[0]) : Surface{};
      bound.depth = GetSurface(targets.depth);
   }
   return bound;
}

void LatchedSurface::Latch(const Surface& new_surface, uint64_t frame)
{
   if (!new_surface.resource)
      return;
   {
      // Most draws of a pass find it latched
      std::shared_lock lock(mutex);
      if (stamp == frame && surface.resource == new_surface.resource && surface.format == new_surface.format)
         return;
   }
   std::scoped_lock lock(mutex);
   surface = new_surface;
   stamp = frame;
}

std::optional<Surface> LatchedSurface::Get(uint64_t frame) const
{
   Surface latched;
   {
      std::shared_lock lock(mutex);
      if (!Frames::IsThisOrLast(stamp, frame))
         return std::nullopt;
      latched = surface;
   }
   if (latched.original_id)
   {
      const auto info = Resources::Descriptors::D3D12::FindResource(latched.original);
      if (!info || info->id != latched.original_id)
         return std::nullopt;
      if (latched.resource != latched.original && Resources::Mirrors::FindMirror(latched.original) != latched.resource)
         return std::nullopt;
   }
   return latched;
}

bool LatchedSurface::Holds(const Surface& other) const
{
   std::shared_lock lock(mutex);
   return other.original && surface.original == other.original;
}

// ---- Our textures ----

std::optional<Texture> GetTexture(ID3D12GraphicsCommandList* command_list, uint64_t name, uint2 size, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
   D3D12_RESOURCE_STATES rest)
{
   const ComPtr<ID3D12Device> device = GetDevice(command_list);
   if (!device)
      return std::nullopt;
   // Not GetTexture at once: that drops the entry's tag
   std::optional<Texture> texture = DB::FindTexture(device.Get(), name);
   if (!texture || GetSize(*texture) != size || texture->resource->GetDesc().Format != format)
      texture = DB::GetTexture(device.Get(), name, size.x, size.y, format, flags, rest);
   if (!texture || !texture->resource || !Retain(command_list, texture->resource.Get()))
      return std::nullopt;
   return texture;
}

std::optional<Texture> FindTexture(ID3D12GraphicsCommandList* command_list, uint64_t name)
{
   const ComPtr<ID3D12Device> device = GetDevice(command_list);
   std::optional<Texture> texture = device ? DB::FindTexture(device.Get(), name) : std::nullopt;
   if (!texture || !texture->resource || !Retain(command_list, texture->resource.Get()))
      return std::nullopt;
   return texture;
}

uint2 GetSize(const Texture& texture)
{
   return GetSize(texture.resource.Get());
}

void ReleaseTextures(ID3D12Device* device, std::initializer_list<uint64_t> names)
{
   for (const uint64_t name : names)
      Resources::Allocator::D3D12::Release(device, name);
}

// ---- Recording ----

bool Retain(ID3D12GraphicsCommandList* command_list, ID3D12Pageable* object)
{
   Hooks::Lifetime::D3D12::RetainedObject retained;
   Hooks::Lifetime::D3D12::Replace(retained, ComPtr<IUnknown>(object));
   return Hooks::Lifetime::D3D12::Reference(command_list, retained) != nullptr;
}

void Transition(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after, UINT subresource)
{
   if (before == after)
      return;
   Hooks::Scope::Guard scope;
   const D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION, .Transition = {resource, subresource, before, after}};
   command_list->ResourceBarrier(1, &barrier);
}

void Clear(ID3D12GraphicsCommandList* command_list, const Texture& target, const std::array<float, 4>& color)
{
   Hooks::Scope::Guard scope;
   command_list->ClearRenderTargetView(target.rtv, color.data(), 0, nullptr);
}

bool Draw(ID3D12GraphicsCommandList* command_list, const Pass& pass, const PassTarget& target, uint2 size)
{
   return Luma::Draw::D3D12::DrawResources(command_list, {.name = pass.name, .vertex_shader = COPY_VS, .pixel_shader = pass.shader, .inputs = {.sources = {pass.sources.begin(), pass.sources.size()}, .constants = pass.constants}, .target = target, .viewport_size = size, .blend = pass.blend});
}

bool Draw(ID3D12GraphicsCommandList* command_list, const Pass& pass, const Texture& target)
{
   Transition(command_list, target.resource.Get(), READABLE, D3D12_RESOURCE_STATE_RENDER_TARGET);
   const bool drawn = Draw(command_list, pass, PassTarget{.texture = {.resource = target.resource.Get()}}, GetSize(target));
   Transition(command_list, target.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READABLE);
   return drawn;
}

bool Dispatch(ID3D12GraphicsCommandList* command_list, const Pass& pass, std::initializer_list<PassTexture> outputs, uint2 groups)
{
   return Luma::Draw::D3D12::DispatchResources(command_list, {.name = pass.name, .shader = pass.shader, .inputs = {.sources = {pass.sources.begin(), pass.sources.size()}, .constants = pass.constants}, .outputs = {outputs.begin(), outputs.size()}, .groups = groups});
}

// ---- SMAA ----

bool DrawSmaa(ID3D12GraphicsCommandList* command_list, const Smaa& inputs, const PassTarget& target, uint2 size)
{
   const auto area = FindTexture(command_list, "smaa_area_tex_sharp_u"_h);
   const auto search = FindTexture(command_list, "smaa_search_tex"_h);
   const auto edges = GetTexture(command_list, "yk_smaa_edges"_h, size, DXGI_FORMAT_R8G8_UNORM);
   const auto weights = GetTexture(command_list, "yk_smaa_weights"_h, size, DXGI_FORMAT_R8G8B8A8_UNORM);
   if (!area || !search || !edges || !weights)
      return false;
   const bool t2x = inputs.velocity.resource != nullptr;
   // The predication's threshold scale and strength: plain ULTRA without it
   const std::array<float, 8> constants = {1.f / float(size.x), 1.f / float(size.y), float(size.x), float(size.y), inputs.predicated ? 2.f : 1.f, inputs.predicated ? 0.5f : 0.f, inputs.subsample, 0.f};
   const auto draw = [&](std::string_view name, uint64_t vertex_shader, uint64_t pixel_shader, std::initializer_list<PassTexture> sources, const PassTarget& pass_target) {
      return Luma::Draw::D3D12::DrawResources(command_list, {.name = name, .vertex_shader = vertex_shader, .pixel_shader = pixel_shader, .inputs = {.sources = {sources.begin(), sources.size()}, .constants = ToConstants(constants), .constants_register = 1}, .target = pass_target, .viewport_size = size, .vertex_count = 3});
   };
   const auto draw_into = [&](std::string_view name, uint64_t vertex_shader, uint64_t pixel_shader, std::initializer_list<PassTexture> sources, const Texture& texture) {
      Transition(command_list, texture.resource.Get(), READABLE, D3D12_RESOURCE_STATE_RENDER_TARGET);
      const bool drawn = draw(name, vertex_shader, pixel_shader, sources, {.texture = {.resource = texture.resource.Get()}});
      Transition(command_list, texture.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, READABLE);
      return drawn;
   };
   const PassTexture edges_source = {.resource = edges->resource.Get()};
   const PassTexture weights_source = {.resource = weights->resource.Get()};
   if (!draw_into("SMAA edges", "YK_SMAAEdgesVS"_h, "YK_SMAAEdgesPS"_h, {inputs.color, inputs.predication}, *edges) ||
      !draw_into("SMAA weights", "YK_SMAAWeightsVS"_h, t2x ? "YK_SMAAT2xWeightsPS"_h : "YK_SMAAWeightsPS"_h, {edges_source, {.resource = area->resource.Get()}, {.resource = search->resource.Get()}}, *weights))
      return false;
   if (t2x)
      return draw("SMAA T2x blending", "YK_SMAABlendingVS"_h, "YK_SMAAT2xBlendingPS"_h, {inputs.color, weights_source, inputs.velocity}, target);
   return draw("SMAA blending", "YK_SMAABlendingVS"_h, "YK_SMAABlendingPS"_h, {inputs.color, weights_source}, target);
}

bool DrawRcas(ID3D12GraphicsCommandList* command_list, const PassTexture& source, const PassTarget& target, uint2 size, float sharpness)
{
   const std::array<float, 4> constants = {float(size.x), float(size.y), sharpness, 1.f}; // The canvas's paper white
   return Draw(command_list, {.name = "RCAS", .shader = "YK_RCAS"_h, .sources = {source}, .constants = ToConstants(constants)}, target, size);
}

// ---- Bloom ----

ID3D12Resource* DrawBloomLevels(ID3D12GraphicsCommandList* command_list, const PassTexture& source, uint2 size, float sigma)
{
   using Resources::Allocator::D3D12::Transient;
   constexpr DXGI_FORMAT FORMAT = DXGI_FORMAT_R16G16B16A16_FLOAT;
   const auto acquire = [&](uint2 texture_size, UINT16 mips) {
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = texture_size.x, .Height = texture_size.y, .DepthOrArraySize = 1, .MipLevels = mips, .Format = FORMAT, .SampleDesc = {1, 0}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      return Resources::Allocator::D3D12::AcquireTransient(command_list, desc, READABLE);
   };
   // The vertical passes write the levels, the horizontal ones a texture for each
   const uint2 half = {std::max(size.x / 2, 1u), std::max(size.y / 2, 1u)};
   const auto get_level_size = [&](uint32_t level) { return uint2{std::max(half.x >> level, 1u), std::max(half.y >> level, 1u)}; };
   if (std::max(half.x, half.y) >> (BLOOM_MIPS - 1) == 0)
      return nullptr;
   const Transient levels = acquire(half, UINT16(BLOOM_MIPS));
   std::array<Transient, BLOOM_MIPS> horizontal;
   std::array<uint2, BLOOM_MIPS> horizontal_sizes;
   for (uint32_t i = 0; i < BLOOM_MIPS; i++)
   {
      horizontal_sizes[i] = {get_level_size(i).x, i == 0 ? size.y : get_level_size(i - 1).y};
      horizontal[i] = acquire(horizontal_sizes[i], 1);
      if (!horizontal[i])
         return nullptr;
   }
   if (!levels)
      return nullptr;

   const auto draw = [&](std::string_view name, uint64_t shader, const PassTexture& from, uint2 from_size, Math::float2 axis, const PassTexture& to, uint2 to_size, const D3D12_RENDER_TARGET_BLEND_DESC& blend = OPAQUE_BLEND) {
      const std::array<float, 8> constants = {float(from_size.x), float(from_size.y), 1.f / float(from_size.x), 1.f / float(from_size.y), axis.x, axis.y, sigma, 0.f};
      Transition(command_list, to.resource, READABLE, D3D12_RESOURCE_STATE_RENDER_TARGET, to.first_mip);
      const bool drawn = Luma::Draw::D3D12::DrawResources(command_list, {.name = name, .vertex_shader = "YK_BloomVS"_h, .pixel_shader = shader, .inputs = {.sources = {&from, 1}, .constants = ToConstants(constants), .constants_register = 11}, .target = {.texture = to}, .viewport_size = to_size, .vertex_count = 3, .blend = blend});
      Transition(command_list, to.resource, D3D12_RESOURCE_STATE_RENDER_TARGET, READABLE, to.first_mip);
      return drawn;
   };
   constexpr Math::float2 X = {1.f, 0.f};
   constexpr Math::float2 Y = {0.f, 1.f};
   const auto level = [&](uint32_t i) { return PassTexture{.resource = levels.Get(), .format = FORMAT, .first_mip = i, .mips = 1}; };
   for (uint32_t i = 0; i < BLOOM_MIPS; i++)
   {
      const PassTexture row = {.resource = horizontal[i].Get(), .format = FORMAT, .mips = 1};
      if (!draw("Bloom downsample X", "YK_BloomDownsamplePS"_h, i == 0 ? source : level(i - 1), i == 0 ? size : get_level_size(i - 1), X, row, horizontal_sizes[i]) ||
         !draw("Bloom downsample Y", i == 0 ? "YK_BloomPrefilterPS"_h : "YK_BloomDownsamplePS"_h, row, horizontal_sizes[i], Y, level(i), get_level_size(i)))
         return nullptr;
   }
   // Half of each: the shader's alpha is 0.5
   constexpr D3D12_RENDER_TARGET_BLEND_DESC ACCUMULATE = {.BlendEnable = TRUE, .SrcBlend = D3D12_BLEND_SRC_ALPHA, .DestBlend = D3D12_BLEND_INV_SRC_ALPHA, .BlendOp = D3D12_BLEND_OP_ADD, .SrcBlendAlpha = D3D12_BLEND_ONE, .DestBlendAlpha = D3D12_BLEND_ZERO, .BlendOpAlpha = D3D12_BLEND_OP_ADD, .LogicOp = D3D12_LOGIC_OP_NOOP, .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL};
   for (uint32_t i = BLOOM_MIPS - 1; i > 0; i--)
   {
      if (!draw("Bloom upsample", "YK_BloomAccumulatePS"_h, level(i), get_level_size(i), X, level(i - 1), get_level_size(i - 1), ACCUMULATE))
         return nullptr;
   }
   return levels.Get();
}

// ---- Registration ----

void RegisterShadersAndTextures()
{
   using Define = std::pair<std::string_view, std::string_view>;
   constexpr Define SHARP_U[] = {{"SMAA_SMOOTH_U_SHAPES", "0"}};
   constexpr Define SHARP_U_T2X[] = {{"SMAA_SMOOTH_U_SHAPES", "0"}, {"SMAA_T2X", "1"}};
   constexpr Define ONE_SLICE[] = {{"GTVBAO_SLICE_COUNT", "1.0"}};
   constexpr Define NO_FINAL_APPLY[] = {{"XE_GTAO_FINAL_APPLY", "0"}};
   constexpr Define FINAL_APPLY[] = {{"XE_GTAO_FINAL_APPLY", "1"}};
   constexpr std::string_view DLAA = "Luma_YK_DLAA.hlsl";
   constexpr std::string_view SMAA = "Luma_YK_SMAA.hlsl";
   constexpr std::string_view XEGTAO = "Luma_YK_XeGTAO.hlsl";
   constexpr std::string_view BLOOM = "Luma_YK_Bloom.hlsl";
   constexpr std::string_view BLOOM_LEVELS = "Luma_YK_BloomLevels.hlsl";
   // D3D12 can't mix the game's DXIL with DXBC in a pipeline, nor can one of ours: everything is shader model 6
   const Shaders::Files::CustomShader shaders[] = {
      {.name = "YK_CopyVS", .file = "Core/Luma_Copy_VS.vs_5_0.hlsl", .target = "vs_6_0"},
      {.name = "YK_CopyPS", .file = DLAA, .target = "ps_6_0", .entry = "copy_ps"},
      {.name = "YK_MotionVectorsPS", .file = DLAA, .target = "ps_6_0", .entry = "motion_vectors_ps"},
      {.name = "YK_ReactiveMaskPS", .file = DLAA, .target = "ps_6_0", .entry = "reactive_mask_ps"},
      {.name = "YK_WaterMaskPS", .file = DLAA, .target = "ps_6_0", .entry = "transparency_mask_ps"},
      {.name = "YK_DecodePS", .file = DLAA, .target = "ps_6_0", .entry = "decode_ps"},
      {.name = "YK_EncodePS", .file = DLAA, .target = "ps_6_0", .entry = "encode_ps"},
      {.name = "YK_FrameGenerationScenePS", .file = "Luma_YK_FrameGenerationScene.hlsl", .target = "ps_6_0"},
      {.name = "YK_SMAAPredicationPS", .file = "Luma_YK_SMAAPredication.hlsl", .target = "ps_6_0"},
      {.name = "YK_SMAAEdgesVS", .file = SMAA, .target = "vs_6_0", .entry = "smaa_edge_detection_vs", .defines = SHARP_U},
      {.name = "YK_SMAAEdgesPS", .file = SMAA, .target = "ps_6_0", .entry = "smaa_edge_detection_ps", .defines = SHARP_U},
      {.name = "YK_SMAAWeightsVS", .file = SMAA, .target = "vs_6_0", .entry = "smaa_blending_weight_calculation_vs", .defines = SHARP_U},
      {.name = "YK_SMAAWeightsPS", .file = SMAA, .target = "ps_6_0", .entry = "smaa_blending_weight_calculation_ps", .defines = SHARP_U},
      {.name = "YK_SMAABlendingVS", .file = SMAA, .target = "vs_6_0", .entry = "smaa_neighborhood_blending_vs", .defines = SHARP_U},
      {.name = "YK_SMAABlendingPS", .file = SMAA, .target = "ps_6_0", .entry = "smaa_neighborhood_blending_ps", .defines = SHARP_U},
      {.name = "YK_SMAAT2xWeightsPS", .file = SMAA, .target = "ps_6_0", .entry = "smaa_blending_weight_calculation_ps", .defines = SHARP_U_T2X},
      {.name = "YK_SMAAT2xBlendingPS", .file = SMAA, .target = "ps_6_0", .entry = "smaa_neighborhood_blending_ps", .defines = SHARP_U_T2X},
      {.name = "YK_SMAAT2xResolvePS", .file = "Luma_YK_SMAAT2xResolve.hlsl", .target = "ps_6_0"},
      {.name = "YK_RCAS", .file = "Core/Luma_RCAS_PS.hlsl", .target = "ps_6_0", .entry = "sharpen_ps"},
      {.name = "YK_GTAOPrefilterCS", .file = XEGTAO, .target = "cs_6_0", .entry = "prefilter_depths16x16_cs"},
      {.name = "YK_GTAOMainCS", .file = XEGTAO, .target = "cs_6_0", .entry = "main_pass_cs"},
      {.name = "YK_GTVBAOMainCS", .file = XEGTAO, .target = "cs_6_0", .entry = "gtvbao_main_pass_cs"},
      {.name = "YK_GTVBAOTemporalMainCS", .file = XEGTAO, .target = "cs_6_0", .entry = "gtvbao_main_pass_cs", .defines = ONE_SLICE},
      {.name = "YK_GTAOHistoryCS", .file = XEGTAO, .target = "cs_6_0", .entry = "temporal_pass_cs"},
      {.name = "YK_GTAODenoiseCS", .file = XEGTAO, .target = "cs_6_0", .entry = "denoise_pass_cs", .defines = NO_FINAL_APPLY},
      {.name = "YK_GTAOLastDenoiseCS", .file = XEGTAO, .target = "cs_6_0", .entry = "denoise_pass_cs", .defines = FINAL_APPLY},
      {.name = "YK_GTAOApplyPS", .file = XEGTAO, .target = "ps_6_0", .entry = "apply_ps", .defines = FINAL_APPLY},
      {.name = "YK_GlowFoldPS", .file = BLOOM, .target = "ps_6_0", .entry = "fold_ps"},
      {.name = "YK_GlowSumPS", .file = BLOOM, .target = "ps_6_0", .entry = "composite_ps"},
      {.name = "YK_GlowApplyPS", .file = BLOOM, .target = "ps_6_0", .entry = "apply_ps"},
      {.name = "YK_BloomVS", .file = BLOOM_LEVELS, .target = "vs_6_0", .entry = "bloom_main_vs"},
      {.name = "YK_BloomDownsamplePS", .file = BLOOM_LEVELS, .target = "ps_6_0", .entry = "bloom_downsample_ps"},
      {.name = "YK_BloomPrefilterPS", .file = BLOOM_LEVELS, .target = "ps_6_0", .entry = "bloom_prefilter_ps"},
      {.name = "YK_BloomAccumulatePS", .file = BLOOM_LEVELS, .target = "ps_6_0", .entry = "bloom_accumulate_ps"},
   };
   for (const auto& shader : shaders)
      Shaders::Files::AddCustom(shader);
   // Their users make them again when their size changes
   for (const auto name : {"yk_object_motion", "yk_reactive", "yk_water_scene", "yk_water_mask", "yk_predication", "yk_smaa_edges", "yk_smaa_weights", "yk_smaa_color", "yk_t2x_0", "yk_t2x_1", "yk_t2x_resolved", "yk_gtao_depth", "yk_gtao_normals", "yk_gtao_working_0", "yk_gtao_working_1", "yk_gtao_history_0", "yk_gtao_history_1", "yk_gtao_final", "yk_bloom_input", "yk_glow_scene"})
      DB::RegisterRuntimeTexture(name, DB::Invalidation::None);
   // Core registers the SMAA tables for its own SMAA only, and its texture folder scan leaves them out
   for (const std::string name : {"smaa_area_tex_sharp_u", "smaa_search_tex"})
      DB::Register({.name_hash = Luma::Utils::Hash::Name(name), .name = name, .kind = DB::Kind::Texture, .file = name + ".dds"});
#if DEVELOPMENT
   DB::RegisterRuntimeTexture("yk_reactive_view", DB::Invalidation::None);
#endif
}
} // namespace Passes
