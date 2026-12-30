#include "Trace/Vulkan/VulkanCapture.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <tuple>
#include <utility>

#include <Windows.h>

#include "Game/Vulkan/VulkanDrawEvents.hpp"
#include "Handlers/Handlers.hpp"
#include "Log/Log.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanBufferCopies.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/StateNames.hpp"
#include "Trace/Vulkan/VulkanDebugDraw.hpp"
#include "Trace/Vulkan/VulkanRayTracing.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"
#include "Trace/Vulkan/VulkanStats.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Trace {
namespace Vulkan {
bool Reads(const Shaders::Database::Shader& shader, Shaders::Container::BindingType type, uint32_t space, uint32_t slot)
{
   return !shader.bindings.found || Shaders::Container::Declares(shader.bindings, type, space, slot);
}

bool IsLumaView(const Readback::View& view)
{
   return view.kind == Readback::ViewKind::ShaderResource && view.space == Resources::Bindings::VULKAN_SET && view.slot >= Resources::Bindings::VULKAN_FIRST_TEXTURE;
}

namespace {
using Shaders::Container::BindingType;

// What a capture may copy of constant buffer contents, so a frame of thousands of draws doesn't run out of memory
constexpr uint64_t MAX_COPIED_BYTES = 64ull << 20;
constexpr uint32_t MAX_CONSTANT_BUFFER_BYTES = 65536;
std::atomic<uint64_t> copied_bytes = 0;

struct TrackedReading
{
   Track::Target target;
   Track::Reading reading;
};

// Readings are handed to Track outside this lock
std::mutex tracked_mutex;
std::optional<TrackedReading> tracked_reading;

// A reading or a watch's sample whose copy was submitted. The oldest first, under the same lock.
struct AwaitedCopy
{
   ConstantCopy copy;
   uint32_t presents = 0;
   std::optional<TrackedReading> reading; // Without its contents
   uint64_t watch = 0;
};

constexpr uint32_t MAX_AWAITED_PRESENTS = 16;
std::vector<AwaitedCopy> awaited;

Capture::Resource DescribeImage(const Image& image)
{
   constexpr std::array<std::string_view, 3> TYPES = {"Texture1D", "Texture2D", "Texture3D"};
   Capture::Resource described = {
      .id = FormatId(ToId(image.handle)),
      .type = std::string(TYPES[std::min<size_t>(image.type, 2)]),
      .format = uint32_t(Utils::Format::Vulkan::ToDXGI(image.format)),
      .size = {image.extent.width, image.extent.height, image.type == VK_IMAGE_TYPE_3D ? image.extent.depth : image.layers, image.mips},
   };
   if (image.samples > VK_SAMPLE_COUNT_1_BIT)
      described.type += std::format(" ({}x MSAA)", uint32_t(image.samples));
   if (image.swapchain != VK_NULL_HANDLE)
      described.debug_name = "Swapchain image";
   if (image.game_extent.width > 0)
      described.in_place_game_size = {image.game_extent.width, image.game_extent.height, described.size[2], image.mips};
   if (image.game_format != VK_FORMAT_UNDEFINED || described.in_place_game_size)
   {
      described.in_place_from = uint32_t(Utils::Format::Vulkan::ToDXGI(image.game_format != VK_FORMAT_UNDEFINED ? image.game_format : image.format));
      if (image.origin.kind != Resources::Chains::OriginKind::Rule)
         described.in_place_origin = image.origin;
   }
   return described;
}

Capture::Resource DescribeBuffer(const Buffer& buffer)
{
   return {.id = FormatId(ToId(buffer.handle)), .type = "Buffer", .size = {uint32_t(std::min<VkDeviceSize>(buffer.size, UINT32_MAX)), 1, 1, 1}};
}

Capture::View DescribeView(const ImageView* view, uint32_t slot, uint32_t space = 0)
{
   Capture::View described = {.slot = slot, .space = space};
   if (!view || !view->image)
   {
      described.resource.type = view ? "Unknown" : "Null";
      return described;
   }
   described.resource = DescribeImage(*view->image);
   described.format = uint32_t(Utils::Format::Vulkan::ToDXGI(view->format));
   described.mip = view->range.baseMipLevel;
   const std::array<uint32_t, 4>& size = described.resource.size;
   described.size = {std::max(size[0] >> described.mip, 1u), std::max(size[1] >> described.mip, 1u),
      view->image->type == VK_IMAGE_TYPE_3D ? std::max(size[2] >> described.mip, 1u) : view->range.layerCount};
   return described;
}

Capture::View DescribeBufferBinding(const Buffer* buffer, VkFormat format, VkDeviceSize size, uint32_t slot, uint32_t space)
{
   Capture::View described = {.slot = slot, .format = uint32_t(Utils::Format::Vulkan::ToDXGI(format)), .space = space};
   if (buffer)
      described.resource = DescribeBuffer(*buffer);
   else
      described.resource.type = "Null";
   described.size = {uint32_t(std::min<VkDeviceSize>(size, UINT32_MAX)), 1, 1};
   return described;
}

Capture::Sampler DescribeSampler(const Sampler& sampler, uint32_t slot, uint32_t space)
{
   // D3D12_FILTER's bits
   const uint32_t filter = (sampler.anisotropic ? 0x55u : (uint32_t(sampler.min == VK_FILTER_LINEAR) << 4) | (uint32_t(sampler.mag == VK_FILTER_LINEAR) << 2) | uint32_t(sampler.mip == VK_SAMPLER_MIPMAP_MODE_LINEAR)) |
      (sampler.compare ? 0x80u : 0u);
   const auto address = [](VkSamplerAddressMode mode) -> uint32_t {
      switch (mode)
      {
      case VK_SAMPLER_ADDRESS_MODE_REPEAT: return 1;
      case VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT: return 2;
      case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE: return 3;
      case VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER: return 4;
      default: return 5;
      }
   };
   const std::array<uint32_t, 3> addresses = {address(sampler.address[0]), address(sampler.address[1]), address(sampler.address[2])};
   return {slot, StateNames::GetFilterName(filter), filter, addresses,
      std::format("{} {} {}", StateNames::GetAddressName(addresses[0]), StateNames::GetAddressName(addresses[1]), StateNames::GetAddressName(addresses[2])),
      sampler.mip_lod_bias, space};
}

// Where the GPU reads a constant buffer
struct ContentSource
{
   std::shared_ptr<const Buffer> buffer;
   VkDeviceSize offset = 0;
   VkDeviceSize size = 0;
};

// A uniform buffer's descriptor, cut to what the shader declares and the buffer has
std::pair<Capture::ConstantBuffer, ContentSource> DescribeConstantBuffer(const Shaders::Database::Shader& shader, ShaderStage stage, uint32_t space, uint32_t slot,
   const Descriptor& descriptor)
{
   Capture::ConstantBuffer described = {.stage = stage, .slot = slot, .contents_ranged = true, .space = space};
   if (!descriptor.contents.empty())
   {
      described.id = "push data";
      described.contents = descriptor.contents;
      described.size = described.view_size = uint32_t(described.contents.size());
      described.constant_count = (described.view_size + 15) / 16;
      described.heap_type = "Push constants";
   }
   if (!descriptor.buffer)
      return {std::move(described), ContentSource()};
   const Buffer& buffer = *descriptor.buffer;
   VkDeviceSize size = std::min<VkDeviceSize>(descriptor.range, MAX_CONSTANT_BUFFER_BYTES);
   for (const Shaders::Container::Binding& binding : shader.bindings.bindings)
   {
      if (binding.size > 0 && Shaders::Container::Covers(binding, BindingType::ConstantBuffer, space, slot))
         size = std::min<VkDeviceSize>(size, binding.size);
   }
   size = descriptor.offset < buffer.size ? std::min(size, buffer.size - descriptor.offset) : 0;
   described.id = FormatId(ToId(buffer.handle));
   described.size = uint32_t(std::min<VkDeviceSize>(buffer.size, UINT32_MAX));
   described.view_size = uint32_t(size);
   described.first_constant = uint32_t(descriptor.offset / 16);
   described.constant_count = uint32_t((size + 15) / 16);
   return {std::move(described), {descriptor.buffer, descriptor.offset, size}};
}

std::optional<Capture::ConstantBuffer> DescribePushConstants(const Shaders::Database::Shader& shader, ShaderStage stage, const CommandBuffer::State& state)
{
   constexpr uint32_t SPACE = Shaders::Spirv::PUSH_CONSTANT_SPACE;
   for (const Shaders::Container::Binding& binding : shader.bindings.bindings)
   {
      if (!Shaders::Container::Covers(binding, BindingType::ConstantBuffer, SPACE, 0))
         continue;
      Capture::ConstantBuffer described = {.stage = stage, .slot = 0, .id = "push constants", .size = binding.size, .contents_ranged = true, .space = SPACE};
      described.contents.assign(state.push_constants.begin(), state.push_constants.begin() + std::min<size_t>(binding.size, state.push_constants.size()));
      described.view_size = uint32_t(described.contents.size());
      described.constant_count = uint32_t((described.contents.size() + 15) / 16);
      described.heap_type = "Push constants";
      return described;
   }
   return std::nullopt;
}

Capture::ConstantBuffer DescribeLumaBuffer(const Resources::Database::Entry& entry, ShaderStage stage, uint32_t slot, std::span<const std::byte> contents)
{
   return {.stage = stage,
      .slot = slot,
      .id = entry.name,
      .size = entry.size,
      .constant_count = entry.size / 16,
      .contents = {contents.begin(), contents.end()},
      .contents_ranged = true,
      .space = Resources::Bindings::VULKAN_SET,
      .heap_type = "Mapped",
      .view_size = entry.size,
      .luma_name = entry.name};
}

// Luma's cbuffers the shader reads, with what they hold
std::vector<Capture::ConstantBuffer> DescribeLumaBuffers(const Shaders::CompiledShader& compiled, ShaderStage stage, std::span<const std::byte> settings,
   std::span<const std::byte> data)
{
   std::vector<Capture::ConstantBuffer> buffers;
   for (const Shaders::Request& request : compiled.requests)
   {
      const Resources::Database::Entry& entry = Resources::Database::Get(request.entry);
      if (entry.kind != Resources::Database::Kind::ConstantBuffer)
         continue;
      const bool is_settings = request.slot == Resources::LumaCBuffers::GetOptions().settings_slot;
      buffers.push_back(DescribeLumaBuffer(entry, stage, request.slot, is_settings ? settings : data));
   }
   return buffers;
}

// Those of the replaced shader of the stage
std::vector<Capture::ConstantBuffer> DescribeLumaBuffers(const CommandBuffer::State& state, bool compute, ShaderStage stage)
{
   const Shaders::CompiledShader* compiled = state.variants[compute] ? state.variants[compute]->compiled[size_t(stage)].get() : nullptr;
   const Resources::LumaCBuffers::Vulkan::Set& set = state.luma_sets[compute];
   return compiled && !set.settings.empty() ? DescribeLumaBuffers(*compiled, stage, set.settings, set.data) : std::vector<Capture::ConstantBuffer>();
}

std::optional<Capture::ConstantBuffer> FindLumaBuffer(const CommandBuffer::State& state, bool compute, ShaderStage stage, uint32_t slot)
{
   for (Capture::ConstantBuffer& buffer : DescribeLumaBuffers(state, compute, stage))
   {
      if (buffer.slot == slot)
         return std::move(buffer);
   }
   return std::nullopt;
}

void DescribeTargets(Capture::Event& event, const Targets& targets, const BlendState& blend)
{
   for (uint32_t slot = 0; slot < targets.colors.size(); slot++)
   {
      if (!targets.colors[slot].view)
         continue;
      Capture::View& view = event.render_targets.emplace_back(DescribeView(targets.colors[slot].view.get(), slot));
      if (slot < blend.targets.size())
      {
         view.blend = DescribeBlend(blend.targets[slot]);
         view.write_mask = uint8_t(blend.targets[slot].colorWriteMask);
      }
   }
   if (const Attachment& depth = targets.depth.view ? targets.depth : targets.stencil; depth.view)
      event.depth_stencil_view = DescribeView(depth.view.get(), 0);
}

// The pipeline's state with what it leaves dynamic taken from the command buffer
FixedState GetFixedState(const Pipeline& pipeline, const FixedState& set)
{
   FixedState state = pipeline.state;
   VkPipelineRasterizationStateCreateInfo& rasterization = state.rasterization;
   VkPipelineDepthStencilStateCreateInfo& depth_stencil = state.depth_stencil;
   const auto set_faces = [&](auto member) {
      depth_stencil.front.*member = set.depth_stencil.front.*member;
      depth_stencil.back.*member = set.depth_stencil.back.*member;
   };
   for (const VkDynamicState dynamic : pipeline.dynamic)
   {
      switch (dynamic)
      {
      case VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY: state.topology = set.topology; break;
      case VK_DYNAMIC_STATE_CULL_MODE: rasterization.cullMode = set.rasterization.cullMode; break;
      case VK_DYNAMIC_STATE_POLYGON_MODE_EXT: rasterization.polygonMode = set.rasterization.polygonMode; break;
      case VK_DYNAMIC_STATE_FRONT_FACE: rasterization.frontFace = set.rasterization.frontFace; break;
      case VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE: rasterization.depthBiasEnable = set.rasterization.depthBiasEnable; break;
      case VK_DYNAMIC_STATE_DEPTH_BIAS:
         rasterization.depthBiasConstantFactor = set.rasterization.depthBiasConstantFactor;
         rasterization.depthBiasSlopeFactor = set.rasterization.depthBiasSlopeFactor;
         break;
      case VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE: depth_stencil.depthTestEnable = set.depth_stencil.depthTestEnable; break;
      case VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE: depth_stencil.depthWriteEnable = set.depth_stencil.depthWriteEnable; break;
      case VK_DYNAMIC_STATE_DEPTH_COMPARE_OP: depth_stencil.depthCompareOp = set.depth_stencil.depthCompareOp; break;
      case VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE: depth_stencil.stencilTestEnable = set.depth_stencil.stencilTestEnable; break;
      case VK_DYNAMIC_STATE_STENCIL_OP:
         set_faces(&VkStencilOpState::failOp);
         set_faces(&VkStencilOpState::passOp);
         set_faces(&VkStencilOpState::depthFailOp);
         set_faces(&VkStencilOpState::compareOp);
         break;
      case VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK: set_faces(&VkStencilOpState::compareMask); break;
      case VK_DYNAMIC_STATE_STENCIL_WRITE_MASK: set_faces(&VkStencilOpState::writeMask); break;
      case VK_DYNAMIC_STATE_STENCIL_REFERENCE: set_faces(&VkStencilOpState::reference); break;
      default: break;
      }
   }
   return state;
}

BlendState GetBlend(const Pipeline& pipeline, const BlendState& set)
{
   BlendState blend = pipeline.blend;
   const auto each = [&](auto&& apply) {
      if (blend.targets.size() < set.targets.size())
         blend.targets.resize(set.targets.size());
      for (size_t i = 0; i < set.targets.size(); i++)
         apply(blend.targets[i], set.targets[i]);
   };
   for (const VkDynamicState dynamic : pipeline.dynamic)
   {
      if (dynamic == VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT)
         each([](BlendTarget& target, const BlendTarget& value) { target.blendEnable = value.blendEnable; });
      else if (dynamic == VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT)
         each([](BlendTarget& target, const BlendTarget& value) { target.colorWriteMask = value.colorWriteMask; });
      else if (dynamic == VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT)
      {
         each([](BlendTarget& target, const BlendTarget& value) {
            const VkBool32 enable = target.blendEnable;
            const VkColorComponentFlags mask = target.colorWriteMask;
            target = value;
            target.blendEnable = enable;
            target.colorWriteMask = mask;
         });
      }
   }
   return blend;
}

void AddRects(Capture::Event& event, std::span<const VkViewport> viewports, std::span<const VkRect2D> scissors)
{
   for (const VkViewport& viewport : viewports)
      event.viewports.push_back({viewport.x, viewport.y, viewport.width, viewport.height, viewport.minDepth, viewport.maxDepth});
   for (const VkRect2D& scissor : scissors)
      event.scissor_rects.push_back({scissor.offset.x, scissor.offset.y, scissor.offset.x + int32_t(scissor.extent.width), scissor.offset.y + int32_t(scissor.extent.height)});
}

void DescribeScaling(Capture::Event& event, const Resources::Scaling::Vulkan::ScaledRects& scaled)
{
   event.viewports_scaled = scaled.viewport_count > 0;
   event.scissors_scaled = scaled.scissor_count > 0;
   if (event.viewports_scaled)
      event.original_viewports = std::exchange(event.viewports, {});
   if (event.scissors_scaled)
      event.original_scissor_rects = std::exchange(event.scissor_rects, {});
   AddRects(event, std::span(scaled.viewports).first(scaled.viewport_count), std::span(scaled.scissors).first(scaled.scissor_count));
}

// What is known while recording: everything but the descriptors
RecordedCall DescribeCall(const Shaders::Store* store, const CommandBuffer& command_buffer, const Pipeline& pipeline, const Call& call)
{
   const CommandBuffer::State& state = command_buffer.state;
   RecordedCall recorded = {.bound = GetBound(state, call.compute)};
   Capture::Event& event = recorded.event;
   event.type = call.compute ? Capture::EventType::Dispatch : Capture::EventType::Draw;
   event.cross_thread_scaling_overlap = state.scaling_overlap;
   event.name = call.name;
   event.thread = GetCurrentThreadId();
   event.pipeline_hash = pipeline.hash;
   event.native_object = uintptr_t(ToId(pipeline.handle));
   event.linked_pipeline = pipeline.is_linked;
   event.vertex_or_index_count = call.count;
   event.instance_count = call.instances;
   event.start_vertex_or_index = call.first;
   event.base_vertex = call.base_vertex;
   event.start_instance = call.first_instance;
   event.indexed = call.indexed;
   event.indirect = call.indirect;
   event.dispatch = call.groups;
   const Shaders::Variants::Vulkan::Built* variant = state.variants[call.compute].get();
   for (size_t stage = 0; stage < pipeline.shaders.size(); stage++)
   {
      if (!pipeline.stages.Has(ShaderStage(stage)))
         continue;
      const Shaders::Database::Shader* shader = pipeline.shaders[stage];
      Capture::Shader& described = event.shaders.emplace_back(Capture::Shader{.stage = ShaderStage(stage), .hash = shader ? shader->hash : 0, .name = shader ? std::string(shader->name) : std::string()});
      for (const Shaders::Variants::Variant& available : shader&& store ? Shaders::Variants::GetVariants(*store, shader->hash) : std::vector<Shaders::Variants::Variant>())
      {
         if (available.compiled)
            described.variants.push_back(available.source);
      }
      if (shader)
         described.forced = shader->forced_variant.load(std::memory_order_relaxed);
      if (variant && variant->compiled[stage] && !(shader && shader->draw_purple)) // Which is no variant, but the game's changed
         described.variant = variant->sources[stage];
      if (std::optional<Capture::ConstantBuffer> constants = shader ? DescribePushConstants(*shader, ShaderStage(stage), state) : std::nullopt)
         event.constant_buffers.push_back(std::move(*constants));
      event.constant_buffers.append_range(DescribeLumaBuffers(state, call.compute, ShaderStage(stage)));
   }
   if (call.compute)
      return recorded;

   const FixedState fixed = GetFixedState(pipeline, state.fixed);
   event.topology = GetTopology(fixed);
   event.alpha_to_coverage = pipeline.alpha_to_coverage;
   event.blend_factor = pipeline.dynamic.Has(VK_DYNAMIC_STATE_BLEND_CONSTANTS) ? state.blend_constants : pipeline.blend_factor;
   event.depth_stencil = DescribeDepthStencil(fixed);
   event.rasterizer = DescribeRasterizer(fixed);
   event.rasterizer.multisample = pipeline.multisample;
   AddRects(event, pipeline.viewports.empty() ? state.viewports : pipeline.viewports, pipeline.scissors.empty() ? state.scissors : pipeline.scissors);
   recorded.blend = GetBlend(pipeline, state.blend);
   DescribeTargets(event, state.targets, recorded.blend);
   recorded.needs_targets = command_buffer.secondary && !state.targets.known;
   return recorded;
}

// When submitted: the views of the pixel stage (the vertex one without it) or the compute one, the constant buffers of every stage
void DescribeDescriptors(const Objects& objects, Capture::Event& event, const BoundDescriptors& bound)
{
   const auto& shaders = bound.pipeline->shaders;
   for (size_t i = 0; i < shaders.size(); i++)
   {
      const Shaders::Database::Shader* shader = shaders[i];
      if (!shader)
         continue;
      VisitDescriptors(objects, bound, ShaderStage(i), std::nullopt, [&](const Visited& visited) {
         if (!IsUniform(visited.type) || visited.element != 0 || !Reads(*shader, BindingType::ConstantBuffer, visited.space, visited.slot))
            return;
         auto [buffer, source] = DescribeConstantBuffer(*shader, ShaderStage(i), visited.space, visited.slot, visited.descriptor);
         if (source.buffer && copied_bytes.fetch_add(source.size, std::memory_order_relaxed) + source.size <= MAX_COPIED_BYTES)
         {
            buffer.contents = ReadMapped(*source.buffer, source.offset, source.size);
            buffer.heap_type = buffer.contents.empty() ? "Not mapped" : "Mapped";
         }
         event.constant_buffers.push_back(std::move(buffer));
      });
   }
   constexpr std::array VIEW_STAGES = {ShaderStage::Compute, ShaderStage::Pixel, ShaderStage::Vertex, ShaderStage::Mesh};
   const auto view_stage = std::ranges::find_if(VIEW_STAGES, [&](ShaderStage stage) { return shaders[size_t(stage)] != nullptr; });
   if (view_stage == VIEW_STAGES.end())
      return;
   const Shaders::Database::Shader& shader = *shaders[size_t(*view_stage)];
   VisitDescriptors(objects, bound, *view_stage, std::nullopt, [&](const Visited& visited) {
      const auto& [space, slot, element, type, descriptor] = visited;
      if (IsUniform(type))
         return;
      if (descriptor.sampler && Reads(shader, BindingType::Sampler, space, slot))
         event.samplers.push_back(DescribeSampler(*descriptor.GetSampler(), slot, space));
      if (type == VK_DESCRIPTOR_TYPE_SAMPLER)
         return;
      const bool reads = Reads(shader, BindingType::ShaderResource, space, slot);
      const bool writes = IsStorage(type) && Reads(shader, BindingType::UnorderedAccess, space, slot);
      if (!reads && !writes)
         return;
      Capture::View view = descriptor.buffer ? DescribeBufferBinding(descriptor.buffer.get(), VK_FORMAT_UNDEFINED, descriptor.range, slot, space)
         : descriptor.buffer_view            ? DescribeBufferBinding(descriptor.buffer_view->buffer.get(), descriptor.buffer_view->format, descriptor.buffer_view->range, slot, space)
                                             : DescribeView(descriptor.image.get(), slot, space);
      if (element > 0)
         view.role = std::format("Element {}", element);
      (writes ? event.unordered_access : event.shader_resources).push_back(std::move(view));
   });
}

// Push constants or one of Luma's, whose contents are known while recording
std::optional<Capture::ConstantBuffer> DescribeRecorded(const CommandBuffer::State& state, const Shaders::Database::Shader& shader, ShaderStage stage, uint32_t space, uint32_t slot)
{
   if (space == Shaders::Spirv::PUSH_CONSTANT_SPACE)
      return DescribePushConstants(shader, stage, state);
   return space == Resources::Bindings::VULKAN_SET ? FindLumaBuffer(state, stage == ShaderStage::Compute, stage, slot) : std::nullopt;
}

// When submitted: the constant buffer of the call, without contents if the CPU can't read them. Null if there is none.
std::optional<Capture::ConstantBuffer> ReadConstantBuffer(const Objects& objects, const BoundDescriptors& bound, const Shaders::Database::Shader& shader, ShaderStage stage,
   uint32_t space, uint32_t slot)
{
   std::optional<Capture::ConstantBuffer> buffer;
   VisitDescriptors(objects, bound, stage, space, [&](const Visited& visited) {
      if (!IsUniform(visited.type) || visited.element != 0 || visited.slot != slot)
         return;
      auto [described, source] = DescribeConstantBuffer(shader, stage, space, slot, visited.descriptor);
      if (source.buffer)
         described.contents = ReadMapped(*source.buffer, source.offset, source.size);
      buffer = std::move(described);
   });
   return buffer;
}

std::string DescribeSource(const Capture::ConstantBuffer& buffer)
{
   return std::format("{}+{}", buffer.id, buffer.first_constant);
}

// What ReadConstantBuffer can't read, the GPU copies
ConstantCopy CopyConstantBuffer(const DeviceDispatch& dispatch, CommandBuffer& recorded, const BoundDescriptors& bound, const Shaders::Database::Shader& shader, ShaderStage stage,
   uint32_t space, uint32_t slot)
{
   ConstantCopy copy;
   VisitDescriptors(*dispatch.objects, bound, stage, space, [&](const Visited& visited) {
      if (!IsUniform(visited.type) || visited.element != 0 || visited.slot != slot)
         return;
      const auto [described, source] = DescribeConstantBuffer(shader, stage, space, slot, visited.descriptor);
      if (!source.buffer || source.size == 0 || !ReadMapped(*source.buffer, source.offset, 1).empty() ||
         copied_bytes.fetch_add(source.size, std::memory_order_relaxed) + source.size > MAX_COPIED_BYTES)
         return;
      copy = {Resources::CBufferReadback::Vulkan::RecordCopy(dispatch, recorded, source.buffer, source.offset, source.size), source.size, DescribeSource(described)};
   });
   return copy;
}

void SubmitWatched(const Objects& objects, std::span<const WatchedCall> calls)
{
   for (const WatchedCall& call : calls)
   {
      const Watches::CbufferRead& read = call.read;
      const std::optional<Capture::ConstantBuffer> buffer = call.recorded ? call.recorded : ReadConstantBuffer(objects, call.bound, *read.shader, read.stage, read.space, read.slot);
      if (!buffer || (!call.recorded && !Reads(*read.shader, BindingType::ConstantBuffer, read.space, read.slot)))
         Watches::AddMiss(read.id, "the shader reads no constant buffer at that slot and space");
      else if (buffer->contents.empty() && call.copy.copy && call.copy.source == DescribeSource(*buffer))
      {
         std::scoped_lock lock(tracked_mutex);
         awaited.push_back({.copy = call.copy, .watch = read.id});
      }
      else if (buffer->contents.empty())
         Watches::AddMiss(read.id, "the constant buffer isn't in memory the CPU can read");
      else
         Watches::AddContents(read.id, buffer->contents);
   }
}

void SubmitTracked(const Objects& objects, std::span<const TrackedCall> calls, uint64_t generation, const Track::Target& target)
{
   const uint32_t count = uint32_t(std::ranges::count(calls, generation, &TrackedCall::generation));
   if (count == 0)
      return;
   uint32_t instance = Track::AdvanceCalls(count);
   for (const TrackedCall& call : calls)
   {
      if (call.generation != generation || instance++ != target.instance)
         continue;
      std::optional<Capture::ConstantBuffer> buffer = call.recorded ? call.recorded : ReadConstantBuffer(objects, call.bound, *call.shader, target.stage, target.space, target.slot);
      if (!buffer)
         continue;
      const bool is_copied = buffer->contents.empty();
      if (is_copied && (!call.copy.copy || call.copy.source != DescribeSource(*buffer)))
         continue;
      TrackedReading reading = {target,
         {.buffer = buffer->id, .first_constant = buffer->first_constant, .constant_count = buffer->constant_count, .contents = std::move(buffer->contents)}};
      std::scoped_lock lock(tracked_mutex);
      if (is_copied)
         awaited.push_back({.copy = call.copy, .reading = std::move(reading)});
      else
         tracked_reading = std::move(reading);
   }
}

} // namespace

bool BoundView::operator==(const BoundView& other) const
{
   const auto get = [](const BoundView& view) {
      const VkImageSubresourceRange range = view.image ? view.image->range : VkImageSubresourceRange();
      return std::tuple(view.image ? view.image->image.get() : nullptr, view.layout, view.image ? view.image->format : view.format, range.aspectMask, range.baseMipLevel,
         range.levelCount, range.baseArrayLayer, range.layerCount, view.buffer.get(), view.offset, view.size);
   };
   return get(*this) == get(other);
}

std::string FormatId(uint64_t id)
{
   return std::format("0x{:X}", id);
}

std::string DescribeMissing(const Readback::View& view)
{
   return std::format("the call has no {} at slot {} (binding) space {} (descriptor set)", Readback::GetName(view.kind), view.slot, view.space);
}

VkImageAspectFlagBits GetAspect(Readback::ViewKind kind, VkImageAspectFlags aspects)
{
   if (kind == Readback::ViewKind::Depth || kind == Readback::ViewKind::Stencil)
      return kind == Readback::ViewKind::Depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT;
   if (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
      return VK_IMAGE_ASPECT_DEPTH_BIT;
   return aspects & VK_IMAGE_ASPECT_STENCIL_BIT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

Recording& GetRecording(CommandBuffer& command_buffer)
{
   if (!command_buffer.recording)
      command_buffer.recording = std::make_shared<Recording>();
   return *command_buffer.recording;
}

Hooks::Vulkan::Functions GetCaptureFunctions()
{
   return Hooks::Vulkan::Functions().set();
}

void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries)
{
   Stats::Vulkan::Add(Stats::Vulkan::Counter::SecondaryCommandBuffers, secondaries.size());
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   if (!found)
      return;
   Recording& recording = GetRecording(*found);
   const Targets& targets = found->state.targets;
   for (const VkCommandBuffer handle : secondaries)
   {
      const std::shared_ptr<CommandBuffer> secondary = dispatch.objects->command_buffers.Find(handle);
      if (!secondary || !secondary->recording)
         continue;
      recording.draws += secondary->recording->draws;
      recording.writes += secondary->recording->writes;
      recording.tracked.append_range(secondary->recording->tracked);
      recording.watched.append_range(secondary->recording->watched);
      // It can run again: its calls are copied
      for (RecordedCall call : secondary->recording->calls)
      {
         if (call.needs_targets && targets.known)
         {
            DescribeTargets(call.event, targets, call.blend);
            call.needs_targets = false;
         }
         recording.calls.push_back(std::move(call));
      }
   }
   if (DebugDraw::IsActive())
      DebugDraw::Vulkan::OnExecuteCommands(dispatch, command_buffer, secondaries);
}

namespace {
Capture::View DescribePassView(const DeviceDispatch& dispatch, const Resources::Database::Vulkan::Image& image, uint32_t slot, std::string_view role)
{
   if (!image)
      return {.slot = slot, .resource = {.type = "Null"}, .role = std::string(role)};
   const VkExtent3D size = image.GetSize();
   const uint32_t format = uint32_t(Utils::Format::Vulkan::ToDXGI(image.format));
   Capture::Resource resource;
   if (image.object) // Luma's aren't followed
   {
      const Resources::Allocator::Vulkan::ImageDesc& desc = image.object->GetDesc();
      resource = DescribeImage({.handle = image.image, .type = desc.type, .format = desc.format, .extent = desc.extent, .mips = desc.mips, .layers = desc.layers});
      resource.debug_name = desc.name;
   }
   else
      resource = Describe(*dispatch.objects, ImageHandle{image.image});
   return {.slot = slot,
      .resource = std::move(resource),
      .format = format,
      .size = {size.width, size.height, image.type == VK_IMAGE_TYPE_3D ? size.depth : image.range.layerCount},
      .mip = image.range.baseMipLevel,
      .role = std::string(role)};
}

// Luma's textures and static samplers of the replaced shaders, once they are bound for the call. Without them the game's shaders run.
void AddLumaViews(const DeviceDispatch& dispatch, const CommandBuffer& command_buffer, bool compute, Capture::Event& event)
{
   const std::shared_ptr<const Shaders::Variants::Vulkan::Built>& variant = command_buffer.state.variants[compute];
   const TextureSet& textures = command_buffer.state.texture_sets[compute];
   if (!variant)
      return;
   if (textures.variant == variant && !textures.made)
   {
      for (Capture::Shader& shader : event.shaders)
         shader.variant.reset();
      std::erase_if(event.constant_buffers, [](const Capture::ConstantBuffer& buffer) { return !buffer.luma_name.empty(); });
      return;
   }
   for (const auto& [index, descriptor] : variant->textures)
   {
      const Resources::Database::Entry& entry = Resources::Database::Get(index);
      Capture::View view = DescribePassView(dispatch, Resources::Database::Vulkan::FindResource(dispatch, command_buffer, entry.name_hash), descriptor.slot, {});
      view.space = Resources::Bindings::VULKAN_SET;
      // Null: it reads zero
      view.resource.type = entry.kind == Resources::Database::Kind::Texture ? "Luma texture" : "Luma runtime texture";
      view.resource.debug_name = entry.name;
      event.shader_resources.push_back(std::move(view));
   }
   const Resources::LumaCBuffers::Vulkan::DeviceSets* luma_sets = variant->reads_samplers ? Shaders::Variants::Vulkan::GetLumaSets(dispatch) : nullptr;
   if (!luma_sets)
      return;
   std::array<bool, Resources::Bindings::D3D12_STATIC_SAMPLERS> reads = {};
   for (const auto& compiled : variant->compiled)
   {
      const std::optional<Shaders::Spirv::Module> module = compiled && compiled->luma_set ? Shaders::Spirv::Reflect(compiled->bytecode) : std::nullopt;
      for (const Shaders::Spirv::Descriptor& descriptor : module ? module->descriptors : std::vector<Shaders::Spirv::Descriptor>())
      {
         const uint32_t sampler = descriptor.slot - Resources::Bindings::VULKAN_FIRST_SAMPLER;
         if (descriptor.space == Resources::Bindings::VULKAN_SET && descriptor.kind == Shaders::Spirv::Descriptor::Kind::Sampler && sampler < reads.size())
            reads[sampler] = true;
      }
   }
   for (uint32_t i = 0; i < reads.size(); i++)
   {
      if (reads[i])
         event.samplers.push_back(DescribeSampler(*MakeSampler(luma_sets->GetSamplerInfos()[i]), Resources::Bindings::VULKAN_FIRST_SAMPLER + i, Resources::Bindings::VULKAN_SET));
   }
}
} // namespace

void HandleCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Call& call, const std::function<void()>& run)
{
   Stats::Vulkan::Add(call.compute ? Stats::Vulkan::Counter::Dispatches : Stats::Vulkan::Counter::Draws);
   CommandBuffer* found = FindCommandBuffer(dispatch, command_buffer);
   const std::shared_ptr<const Pipeline> pipeline = found ? found->state.pipelines[call.compute] : nullptr;
   if (!pipeline)
   {
      Game::DrawEvents::Vulkan::Run(dispatch, command_buffer, call, run);
      return;
   }
   CommandBuffer::State& state = found->state;
   Recording& recording = GetRecording(*found);
   recording.draws++;
   recording.writes++;
   std::optional<RecordedCall> recorded;
   // Taken without a capture too: the next call didn't teach it
   std::shared_ptr<const Resources::Upgrade::Vulkan::Learned> learned = Resources::Upgrade::Vulkan::TakeLearned(dispatch, command_buffer);
   if (Capture::IsRecording())
   {
      recorded = DescribeCall(Shaders::GetStore(dispatch.device).get(), *found, *pipeline, call);
      recorded->learned = std::move(learned);
   }
   if (Track::HasTarget())
   {
      if (const std::optional<Track::MatchedCall> matched = Track::MatchPass(pipeline->shaders, pipeline->stages, pipeline->hash))
      {
         const Track::Target& target = matched->target;
         TrackedCall& tracked = recording.tracked.emplace_back(
            Track::GetGeneration(), matched->shader, GetBound(state, call.compute), DescribeRecorded(state, *matched->shader, target.stage, target.space, target.slot));
         if (!tracked.recorded)
            tracked.copy = CopyConstantBuffer(dispatch, *found, tracked.bound, *matched->shader, target.stage, target.space, target.slot);
      }
   }
   if (Watches::IsArmed())
   {
      for (const Watches::CbufferRead& read : Watches::CountCall(pipeline->shaders, pipeline->stages))
      {
         WatchedCall& watched =
            recording.watched.emplace_back(read, GetBound(state, call.compute), DescribeRecorded(state, *read.shader, read.stage, read.space, read.slot));
         if (!watched.recorded)
            watched.copy = CopyConstantBuffer(dispatch, *found, watched.bound, *read.shader, read.stage, read.space, read.slot);
      }
   }
   const auto record = [&](Capture::Outcome outcome) {
      if (!recorded)
         return;
      recorded->event.outcome = outcome;
      recording.calls.push_back(std::move(*recorded));
      recorded.reset();
   };
   if (Capture::IsAnyStageSkipped(pipeline->shaders, pipeline->stages))
      return record(Capture::Outcome::SkippedByTrace);
   const std::unique_ptr<DebugDraw::Vulkan::MatchedCall> matched = DebugDraw::IsActive() ? DebugDraw::Vulkan::BeginCall(*found, *pipeline, call.compute) : nullptr;
   const auto original = [&] {
      // With the window as the game's callback left it
      if (recorded && !call.compute)
         DescribeScaling(recorded->event, Resources::Scaling::Vulkan::GetScaledRects(dispatch, *found));
      if (recorded)
         AddLumaViews(dispatch, *found, call.compute, recorded->event);
      record(Capture::Outcome::Ran);
      if (matched)
         DebugDraw::Vulkan::BeforeOriginal(dispatch, *found, *matched);
      run();
      if (matched)
         DebugDraw::Vulkan::AfterOriginal(dispatch, *found, *matched);
      if (Readback::IsArmed())
         Readback::Vulkan::ReadAfterCall(dispatch, *found, *pipeline);
      if (DebugDraw::IsActive())
         DebugDraw::Vulkan::CaptureCall(dispatch, *found, call.compute);
   };
   // Luma's passes before the call come before it in the capture too. By reference: a std::function with what it captures would allocate.
   const Game::DrawResult result = Game::DrawEvents::Vulkan::Run(dispatch, command_buffer, call, std::cref(original));
   if (matched)
      DebugDraw::Vulkan::EndCall(dispatch, *found, *matched);
   record(result == Game::DrawResult::Replaced ? Capture::Outcome::Replaced : Capture::Outcome::Skipped);
}

void RecordResourceEvent(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const std::function<void(Capture::Event&)>& describe)
{
   CommandBuffer* found = Capture::IsRecording() ? FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!found)
      return;
   RecordedCall recorded;
   recorded.event.thread = GetCurrentThreadId();
   describe(recorded.event);
   GetRecording(*found).calls.push_back(std::move(recorded));
}

Capture::Resource Describe(const Objects& objects, ImageHandle image)
{
   const std::shared_ptr<const Image> found = objects.images.Find(image.handle);
   return found ? DescribeImage(*found) : Capture::Resource{.id = FormatId(ToId(image.handle)), .type = "Unknown"};
}

Capture::Resource Describe(const Objects& objects, BufferHandle buffer)
{
   const std::shared_ptr<const Buffer> found = objects.buffers.Find(buffer.handle);
   return found ? DescribeBuffer(*found) : Capture::Resource{.id = FormatId(ToId(buffer.handle)), .type = "Unknown"};
}

std::optional<BoundView> FindLumaView(const DeviceDispatch& dispatch, const CommandBuffer& command_buffer, const Readback::View& view, ShaderStage stage)
{
   const bool compute = stage == ShaderStage::Compute;
   const Shaders::Variants::Vulkan::Built* variant = command_buffer.state.variants[compute].get();
   if (!variant || !IsLumaView(view) || !command_buffer.state.texture_sets[compute].made)
      return std::nullopt;
   const auto found = std::ranges::find(variant->textures, view.slot, [](const Shaders::Variants::Vulkan::Texture& texture) { return texture.descriptor.slot; });
   const Resources::Database::Vulkan::Image image = found != variant->textures.end()
      ? Resources::Database::Vulkan::FindResource(dispatch, command_buffer, Resources::Database::Get(found->entry).name_hash)
      : Resources::Database::Vulkan::Image();
   return image ? std::optional(BoundView{.image = std::make_shared<ImageView>(Readback::Vulkan::Describe(dispatch, image)), .layout = image.layout}) : std::nullopt;
}

std::string GetSrPassName(std::string_view provider)
{
   return std::format("Super Resolution ({})", provider);
}

void RecordLumaPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const LumaPass& pass)
{
   using Shaders::Spirv::Descriptor;
   RecordResourceEvent(dispatch, command_buffer, [&](Capture::Event& event) {
      event.type = Capture::EventType::LumaPass;
      event.name = pass.name;
      event.dispatch = pass.groups;
      if (!pass.compute)
      {
         event.vertex_or_index_count = pass.vertex_count;
         event.instance_count = 1;
         event.topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
         AddRects(event, {&pass.viewport, 1}, {&pass.scissor, 1});
      }
      for (const LumaPass::View& view : pass.views)
      {
         Capture::View described;
         if (view.buffer.buffer != VK_NULL_HANDLE)
         {
            const std::shared_ptr<const Buffer> buffer = dispatch.objects->buffers.Find(view.buffer.buffer);
            described = DescribeBufferBinding(buffer.get(), view.format, view.buffer.size, view.slot, view.space);
            if (!buffer)
               described.resource = Describe(*dispatch.objects, BufferHandle{view.buffer.buffer});
            described.role = view.role;
         }
         else
            described = DescribePassView(dispatch, view.image, view.slot, view.role);
         described.space = view.space;
         if (view.kind == Readback::ViewKind::RenderTarget)
         {
            described.blend = DescribeBlend(pass.blend);
            described.write_mask = uint8_t(pass.blend.colorWriteMask);
            event.render_targets.push_back(std::move(described));
         }
         else if (view.kind == Readback::ViewKind::Depth)
         {
            event.depth_stencil_view = std::move(described);
            event.depth_stencil = DescribeDepthStencil({.depth_stencil = pass.depth_stencil});
         }
         else
            (view.kind == Readback::ViewKind::UnorderedAccess ? event.unordered_access : event.shader_resources).push_back(std::move(described));
      }
      for (const auto& [slot, sampler] : pass.samplers)
         event.samplers.push_back(sampler ? DescribeSampler(*sampler, slot, 0) : Capture::Sampler{.slot = slot, .filter = "Unknown"});
      if (!pass.shaders[0].compiled && !pass.shaders[1].compiled) // The game's draws again: what a readback finds the pass by
         event.shaders.push_back({.stage = ShaderStage::Pixel, .luma_shader = event.name});
      for (const LumaPass::CBuffer& cbuffer : pass.cbuffers)
         event.constant_buffers.push_back(DescribeLumaBuffer(Resources::Database::Get(cbuffer.entry), pass.compute ? ShaderStage::Compute : ShaderStage::Pixel, cbuffer.slot, cbuffer.contents));
      for (size_t i = 0; i < pass.shaders.size(); i++)
      {
         const auto& [name, compiled] = pass.shaders[i];
         if (!compiled)
            continue;
         const ShaderStage stage = pass.compute ? ShaderStage::Compute : i == 0 ? ShaderStage::Vertex
                                                                                : ShaderStage::Pixel;
         event.shaders.push_back({.stage = stage, .luma_shader = std::string(name)});
         if (pass.cbuffers.empty())
            event.constant_buffers.append_range(DescribeLumaBuffers(*compiled, stage, pass.settings, pass.data));
         const std::optional<Shaders::Spirv::Module> module = Shaders::Spirv::Reflect(compiled->bytecode);
         for (const Descriptor& descriptor : module ? module->descriptors : std::vector<Descriptor>())
         {
            if (descriptor.space != 0)
               continue;
            if (descriptor.kind == Descriptor::Kind::UniformBuffer)
               event.constant_buffers.push_back({.stage = stage,
                  .slot = pass.constants_register,
                  .id = descriptor.name,
                  .size = uint32_t(pass.constants.size()),
                  .constant_count = uint32_t((pass.constants.size() + 15) / 16),
                  .contents = {pass.constants.begin(), pass.constants.end()},
                  .contents_ranged = true,
                  .heap_type = "Mapped",
                  .view_size = uint32_t(pass.constants.size())});
         }
      }
   });
}

void AddSrPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Capture::SrInfo& info, std::span<const Resources::Database::Vulkan::Image* const> inputs,
   const Resources::Database::Vulkan::Image& output)
{
   constexpr std::array<std::string_view, 12> ROLES = {"Color", "Depth", "Motion Vectors", "Exposure", "Reactive", "Transparency", "Diffuse Albedo", "Specular Albedo",
      "Normals and Roughness", "Specular Hit Distance", "Color Before Transparency", "Depth of Field"};

   RecordResourceEvent(dispatch, command_buffer, [&](Capture::Event& event) {
      event.type = Capture::EventType::LumaPass;
      event.name = GetSrPassName(info.backend);
      event.shaders.push_back({.stage = ShaderStage::Compute, .luma_shader = event.name}); // What a readback finds the pass by
      event.outcome = info.succeeded ? Capture::Outcome::Ran : Capture::Outcome::Skipped;
      event.sr = info;
      for (uint32_t slot = 0; slot < inputs.size(); slot++)
      {
         if (inputs[slot])
            event.shader_resources.push_back(DescribePassView(dispatch, *inputs[slot], slot, ROLES[slot]));
      }
      event.render_targets.push_back(DescribePassView(dispatch, output, 0, "Output"));
      event.render_targets.back().write_mask = 0xF;
   });
}

void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers)
{
   Stats::Vulkan::Add(Stats::Vulkan::Counter::Submits);
   Stats::Vulkan::Add(Stats::Vulkan::Counter::CommandBuffers, command_buffers.size());
   OnSubmitLumaPasses(dispatch, queue, command_buffers);
}

void OnSubmitLumaPasses(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers)
{
   if (DebugDraw::IsActive())
      DebugDraw::Vulkan::OnSubmit(dispatch, queue, command_buffers);
   const bool capturing = Capture::IsCapturing();
   const std::optional<Track::Target> target = Track::HasTarget() ? Track::GetTarget() : std::nullopt;
   if (!capturing && !target && !Watches::IsArmed())
      return;
   const uint64_t generation = Track::GetGeneration();
   const std::string queue_id = capturing ? Capture::GetObjectId(queue) : std::string();
   for (const VkCommandBuffer handle : command_buffers)
   {
      const std::shared_ptr<CommandBuffer> command_buffer = dispatch.objects->command_buffers.Find(handle);
      if (!command_buffer || !command_buffer->recording)
         continue;
      const Recording& recording = *command_buffer->recording;
      if (target)
         SubmitTracked(*dispatch.objects, recording.tracked, generation, *target);
      SubmitWatched(*dispatch.objects, recording.watched);
      if (!capturing)
         continue;
      uint32_t captured = 0;
      // It can be submitted again: its calls are copied
      for (const RecordedCall& call : recording.calls)
      {
         Capture::Event event = call.event;
         event.queue = queue_id;
         event.command_list_id = Capture::GetObjectId(handle);
         if (call.learned)
         {
            event.chain_seed = call.learned->seed;
            event.chain_propagated = call.learned->propagated;
         }
         if (call.bound.pipeline)
         {
            DescribeDescriptors(*dispatch.objects, event, call.bound);
            captured++;
         }
         Capture::Add(std::move(event));
      }
      if (captured < recording.draws)
         Log::Info("Trace: {} of the {} calls of command buffer {} were recorded before the capture started and aren't in it", recording.draws - captured, recording.draws,
            static_cast<const void*>(handle));
   }
}

void ReadBackTracked()
{
   copied_bytes = 0;
   std::optional<TrackedReading> reading;
   std::vector<std::pair<uint64_t, std::vector<std::byte>>> samples;
   {
      std::scoped_lock lock(tracked_mutex);
      reading = std::exchange(tracked_reading, std::nullopt);
      std::erase_if(awaited, [&](AwaitedCopy& copied) {
         std::vector<std::byte> contents(static_cast<size_t>(copied.copy.size));
         if (!Resources::CBufferReadback::Vulkan::TryReadCopy(copied.copy.copy, contents))
            return ++copied.presents > MAX_AWAITED_PRESENTS;
         if (copied.reading)
         {
            copied.reading->reading.contents = std::move(contents);
            reading = std::move(copied.reading);
         }
         else
            samples.emplace_back(copied.watch, std::move(contents));
         return true;
      });
   }
   for (const auto& [watch, contents] : samples)
      Watches::AddContents(watch, contents);
   if (reading)
      Track::SetReading(std::move(reading->reading), &reading->target);
   else if (Track::HasTarget())
      Track::SetReading(std::nullopt);
}

std::optional<BoundView> FindAttachment(const Targets& targets, const Readback::View& view)
{
   using Readback::ViewKind;
   const Attachment none;
   const Attachment& attachment = view.kind == ViewKind::Depth ? targets.depth
      : view.kind == ViewKind::Stencil                         ? targets.stencil
      : view.slot < targets.colors.size()                      ? targets.colors[view.slot]
                                                               : none;
   return attachment.view ? std::optional(BoundView{.image = attachment.view, .layout = attachment.layout}) : std::nullopt;
}

std::optional<BoundView> FindBoundImage(const Objects& objects, const BoundDescriptors& bound, uint64_t id, bool& written)
{
   std::optional<BoundView> found;
   if (!bound.pipeline)
      return found;
   for (size_t i = 0; i < bound.pipeline->shaders.size() && !(found && written); i++)
   {
      const Shaders::Database::Shader* shader = bound.pipeline->shaders[i];
      if (!shader)
         continue;
      VisitDescriptors(objects, bound, ShaderStage(i), std::nullopt, [&](const Visited& visited) {
         const Descriptor& descriptor = visited.descriptor;
         if (written || !descriptor.image || !descriptor.image->image || ToId(descriptor.image->image->handle) != id)
            return;
         written = IsStorage(visited.type) && Reads(*shader, BindingType::UnorderedAccess, visited.space, visited.slot);
         if (written || Reads(*shader, BindingType::ShaderResource, visited.space, visited.slot))
            found = BoundView{.image = descriptor.image, .layout = descriptor.layout};
      });
   }
   return found;
}

std::optional<BoundView> FindBoundView(const Objects& objects, const CommandBuffer& command_buffer, const Readback::View& view, ShaderStage stage)
{
   using Readback::ViewKind;
   const CommandBuffer::State& state = command_buffer.state;
   const bool compute = stage == ShaderStage::Compute;
   const Pipeline* pipeline = state.pipelines[compute].get();
   const Shaders::Database::Shader* shader = pipeline ? pipeline->shaders[size_t(stage)] : nullptr;
   if (!shader)
      return std::nullopt;
   if (view.kind == ViewKind::RenderTarget || view.kind == ViewKind::Depth || view.kind == ViewKind::Stencil)
      return compute ? std::nullopt : FindAttachment(state.targets, view);
   if (view.kind == ViewKind::ConstantBuffer)
   {
      const bool push = view.space == Shaders::Spirv::PUSH_CONSTANT_SPACE;
      if (std::optional<Capture::ConstantBuffer> recorded = push && view.slot != 0 ? std::nullopt : DescribeRecorded(state, *shader, stage, view.space, view.slot))
         return BoundView{.contents = std::move(recorded->contents)};
      if (push)
         return std::nullopt;
   }
   return FindBoundDescriptor(objects, GetBound(state, compute), view, stage);
}

std::optional<BoundView> FindBoundDescriptor(const Objects& objects, const BoundDescriptors& bound, const Readback::View& view, ShaderStage stage)
{
   using Readback::ViewKind;
   const Shaders::Database::Shader* shader = bound.pipeline ? bound.pipeline->shaders[size_t(stage)] : nullptr;
   if (!shader)
      return std::nullopt;
   std::optional<BoundView> found;
   VisitDescriptors(objects, bound, stage, view.space, [&](const Visited& visited) {
      const Descriptor& descriptor = visited.descriptor;
      if (visited.slot != view.slot || visited.element != 0 || visited.type == VK_DESCRIPTOR_TYPE_SAMPLER ||
         IsUniform(visited.type) != (view.kind == ViewKind::ConstantBuffer))
         return;
      if (IsUniform(visited.type))
      {
         if (auto [buffer, source] = DescribeConstantBuffer(*shader, stage, view.space, view.slot, descriptor); source.buffer || !buffer.contents.empty())
            found = BoundView{.buffer = source.buffer, .offset = source.offset, .size = source.size, .contents = std::move(buffer.contents)};
         return;
      }
      if (Reads(*shader, view.kind == ViewKind::UnorderedAccess ? BindingType::UnorderedAccess : BindingType::ShaderResource, view.space, view.slot))
      {
         const BufferView* texels = descriptor.buffer_view.get();
         found = BoundView{.image = descriptor.image,
            .layout = descriptor.layout,
            .buffer = texels ? texels->buffer : descriptor.buffer,
            .offset = texels ? texels->offset : descriptor.offset,
            .size = texels ? texels->range : descriptor.range,
            .format = texels ? texels->format : VK_FORMAT_UNDEFINED};
      }
   });
   return found;
}
} // namespace Vulkan
} // namespace Trace
} // namespace Luma
#endif
