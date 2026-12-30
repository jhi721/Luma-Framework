#pragma once

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanFunctions.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Utils/Hash.hpp"

namespace Luma {
namespace Game {
namespace CommandEvents {
// Which Game::Vulkan::Events the game's calls of a function run, and the calls as they get them
namespace Vulkan {
using Game::Vulkan::CopyCall;
using Game::Vulkan::DynamicBlend;
using Game::Vulkan::DynamicDepthStencil;
using Game::Vulkan::Events;
using Game::Vulkan::RenderingAttachments;
using Hooks::Vulkan::DeviceFunctions;

// Runs the event if the game set it. Its own calls aren't the game's.
template <typename Result, typename... Parameters, typename... Arguments>
Result Notify(Result (*Events::*event)(Parameters...), Arguments&&... arguments)
{
   const auto callback = Registry::GetVulkanEvents().*event;
   if (!callback)
      return Result();
   Hooks::Scope::Guard scope;
   return callback(std::forward<Arguments>(arguments)...);
}

template <auto... EVENTS>
struct On
{
   // Whether the function has to be hooked for them
   static bool IsNeeded() { return ((Registry::GetVulkanEvents().*EVENTS != nullptr) || ...); }

   // With a command's arguments, before it. True skips it. An event that edits what an argument points to leaves it pointing to a copy, which lives until the thread's next one.
   template <typename... Arguments>
   static bool Run(const Arguments&...)
   {
      return false;
   }
};

// The member of DeviceFunctions. Without a specialization no event needs it.
template <auto FUNCTION>
struct CommandEvent
{
   static constexpr bool IsNeeded() { return false; }

   template <typename... Arguments>
   static constexpr bool Run(const Arguments&...)
   {
      return false;
   }
};

// The bind points the stages of a "2" command stand for
template <typename Follow>
void ForEachBindPoint(VkShaderStageFlags stages, Follow&& follow)
{
   if (stages & VK_SHADER_STAGE_COMPUTE_BIT)
      follow(VK_PIPELINE_BIND_POINT_COMPUTE);
   if (stages & (VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT))
      follow(VK_PIPELINE_BIND_POINT_GRAPHICS);
}

template <typename Value>
std::span<const Value> ToSpan(const Value* values, uint32_t count)
{
   return values ? std::span(values, count) : std::span<const Value>();
}

template <typename Target, typename Source, typename Convert>
std::vector<Target> ConvertAll(const Source* values, uint32_t count, Convert&& convert)
{
   std::vector<Target> converted;
   converted.reserve(count);
   for (const Source& value : ToSpan(values, count))
      converted.push_back(convert(value));
   return converted;
}

// The copy that takes the place of what the game gave, for an event to edit
template <typename Value>
std::span<Value> MakeEditable(const Value*& values, uint32_t count)
{
   thread_local std::vector<Value> copy;
   const std::span<const Value> game = ToSpan(values, count);
   copy.assign(game.begin(), game.end());
   if (values)
      values = copy.data();
   return copy;
}

// `stage`: the one it's used for, all it has an entry point for without it
inline void NotifyShader(VkDevice device, Shaders::Spirv::Code& code, std::optional<ShaderStage> stage = {})
{
   if (!Registry::GetVulkanEvents().on_create_shader)
      return;
   Shaders::StageSet stages;
   if (stage)
      stages.Set(*stage);
   else if (const std::optional<Shaders::Spirv::Module>& module = code.GetModule())
      stages = module->stages;
   if (!stages.Any())
      return;
   for (size_t i = 0; i < Shaders::STAGE_COUNT; i++)
   {
      if (stages.Has(ShaderStage(i)))
         Notify(&Events::on_create_shader, device, ShaderStage(i), code.GetHash(), code.GetBytecode());
   }
}

inline void NotifyShader(VkDevice device, const VkShaderModuleCreateInfo& info, std::optional<ShaderStage> stage = {})
{
   Shaders::Spirv::Code code({reinterpret_cast<const uint8_t*>(info.pCode), info.codeSize});
   NotifyShader(device, code, stage);
}

inline std::vector<VkBufferImageCopy2> Convert(const VkBufferImageCopy* regions, uint32_t count)
{
   return ConvertAll<VkBufferImageCopy2>(regions, count, [](const VkBufferImageCopy& region) {
      return VkBufferImageCopy2{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2, nullptr, region.bufferOffset, region.bufferRowLength, region.bufferImageHeight, region.imageSubresource, region.imageOffset,
         region.imageExtent};
   });
}

inline void RunBarrier(VkCommandBuffer command_buffer, VkPipelineStageFlags from, VkPipelineStageFlags to, VkDependencyFlags flags, uint32_t memory_count, const VkMemoryBarrier* memory,
   uint32_t buffer_count, const VkBufferMemoryBarrier* buffers, uint32_t image_count, const VkImageMemoryBarrier* images)
{
   std::vector<VkMemoryBarrier2> memory_barriers = ConvertAll<VkMemoryBarrier2>(memory, memory_count, [&](const VkMemoryBarrier& barrier) {
      return VkMemoryBarrier2{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, barrier.pNext, from, barrier.srcAccessMask, to, barrier.dstAccessMask};
   });
   if (memory_count + buffer_count + image_count == 0)
      memory_barriers.push_back({VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, from, 0, to, 0});
   const std::vector<VkBufferMemoryBarrier2> buffer_barriers = ConvertAll<VkBufferMemoryBarrier2>(buffers, buffer_count, [&](const VkBufferMemoryBarrier& barrier) {
      return VkBufferMemoryBarrier2{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, barrier.pNext, from, barrier.srcAccessMask, to, barrier.dstAccessMask, barrier.srcQueueFamilyIndex,
         barrier.dstQueueFamilyIndex, barrier.buffer, barrier.offset, barrier.size};
   });
   const std::vector<VkImageMemoryBarrier2> image_barriers = ConvertAll<VkImageMemoryBarrier2>(images, image_count, [&](const VkImageMemoryBarrier& barrier) {
      return VkImageMemoryBarrier2{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, barrier.pNext, from, barrier.srcAccessMask, to, barrier.dstAccessMask, barrier.oldLayout, barrier.newLayout,
         barrier.srcQueueFamilyIndex, barrier.dstQueueFamilyIndex, barrier.image, barrier.subresourceRange};
   });
   Notify(&Events::on_barrier, command_buffer,
      VkDependencyInfo{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, flags, uint32_t(memory_barriers.size()), memory_barriers.data(), uint32_t(buffer_barriers.size()), buffer_barriers.data(),
         uint32_t(image_barriers.size()), image_barriers.data()});
}

// clang-format off
template <> struct CommandEvent<&DeviceFunctions::MapMemory> : On<&Events::on_map> {};
template <> struct CommandEvent<&DeviceFunctions::MapMemory2> : On<&Events::on_map> {};
template <> struct CommandEvent<&DeviceFunctions::UnmapMemory> : On<&Events::on_unmap> {};
template <> struct CommandEvent<&DeviceFunctions::UnmapMemory2> : On<&Events::on_unmap> {};
template <> struct CommandEvent<&DeviceFunctions::QueueSubmit> : On<&Events::on_submit> {};
template <> struct CommandEvent<&DeviceFunctions::QueueSubmit2> : On<&Events::on_submit> {};
template <> struct CommandEvent<&DeviceFunctions::CreateImage> : On<&Events::on_create_image, &Events::on_init_image> {};
template <> struct CommandEvent<&DeviceFunctions::GetDeviceImageMemoryRequirements> : On<&Events::on_create_image> {};
template <> struct CommandEvent<&DeviceFunctions::DestroyImage> : On<&Events::on_destroy_image> {};
template <> struct CommandEvent<&DeviceFunctions::CreateImageView> : On<&Events::on_init_image_view> {};
template <> struct CommandEvent<&DeviceFunctions::DestroyImageView> : On<&Events::on_destroy_image_view> {};
template <> struct CommandEvent<&DeviceFunctions::CreateBuffer> : On<&Events::on_create_buffer, &Events::on_init_buffer> {};
template <> struct CommandEvent<&DeviceFunctions::GetDeviceBufferMemoryRequirements> : On<&Events::on_create_buffer> {};
template <> struct CommandEvent<&DeviceFunctions::BindBufferMemory> : On<&Events::on_bind_buffer_memory> {};
template <> struct CommandEvent<&DeviceFunctions::BindBufferMemory2> : On<&Events::on_bind_buffer_memory> {};
template <> struct CommandEvent<&DeviceFunctions::CreateSampler> : On<&Events::on_create_sampler> {};
template <> struct CommandEvent<&DeviceFunctions::WriteSamplerDescriptorsEXT> : On<&Events::on_create_sampler> {};
template <> struct CommandEvent<&DeviceFunctions::CreateShaderModule> : On<&Events::on_create_shader> {};
template <> struct CommandEvent<&DeviceFunctions::CreateGraphicsPipelines> : On<&Events::on_create_shader, &Events::on_create_graphics_pipeline, &Events::on_init_graphics_pipeline> {};
template <> struct CommandEvent<&DeviceFunctions::CreateComputePipelines> : On<&Events::on_create_shader, &Events::on_init_compute_pipeline> {};
template <> struct CommandEvent<&DeviceFunctions::DestroyPipeline> : On<&Events::on_destroy_pipeline> {};
template <> struct CommandEvent<&DeviceFunctions::CreateShadersEXT> : On<&Events::on_create_shader, &Events::on_init_shader_object> {};
template <> struct CommandEvent<&DeviceFunctions::DestroyShaderEXT> : On<&Events::on_destroy_shader_object> {};
template <> struct CommandEvent<&DeviceFunctions::BeginCommandBuffer> : On<&Events::on_begin_command_buffer> {};
template <> struct CommandEvent<&DeviceFunctions::EndCommandBuffer> : On<&Events::on_end_command_buffer> {};
// Once their template's entries are known, by the detours
template <> struct CommandEvent<&DeviceFunctions::CmdPushDescriptorSetWithTemplate> : On<&Events::on_push_descriptors> {};
template <> struct CommandEvent<&DeviceFunctions::CmdPushDescriptorSetWithTemplate2> : On<&Events::on_push_descriptors> {};
template <> struct CommandEvent<&DeviceFunctions::CmdEndRenderPass> : On<&Events::on_end_pass> {};
template <> struct CommandEvent<&DeviceFunctions::CmdEndRenderPass2> : On<&Events::on_end_pass> {};
template <> struct CommandEvent<&DeviceFunctions::CmdEndRendering> : On<&Events::on_end_pass> {};
template <> struct CommandEvent<&DeviceFunctions::CmdEndRendering2> : On<&Events::on_end_pass> {};
// clang-format on

template <>
struct CommandEvent<&DeviceFunctions::FreeMemory> : On<&Events::on_free_memory>
{
   static bool Run(VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks*)
   {
      Notify(&Events::on_free_memory, device, memory);
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::DestroyBuffer> : On<&Events::on_destroy_buffer>
{
   static bool Run(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks*)
   {
      Notify(&Events::on_destroy_buffer, device, buffer);
      return false;
   }
};

// ---- Copies and clears ----

template <>
struct CommandEvent<&DeviceFunctions::CmdUpdateBuffer> : On<&Events::on_update_buffer>
{
   static bool Run(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size, const void* data)
   {
      return Notify(&Events::on_update_buffer, command_buffer, buffer, offset, std::span(static_cast<const std::byte*>(data), size_t(size)));
   }
};

struct CopyEvent : On<&Events::on_copy>
{
   template <typename Info>
   static bool Run(VkCommandBuffer command_buffer, const Info* info)
   {
      return Notify(&Events::on_copy, command_buffer, CopyCall(info));
   }
};

// clang-format off
template <> struct CommandEvent<&DeviceFunctions::CmdCopyBuffer2> : CopyEvent {};
template <> struct CommandEvent<&DeviceFunctions::CmdCopyImage2> : CopyEvent {};
template <> struct CommandEvent<&DeviceFunctions::CmdBlitImage2> : CopyEvent {};
template <> struct CommandEvent<&DeviceFunctions::CmdResolveImage2> : CopyEvent {};
template <> struct CommandEvent<&DeviceFunctions::CmdCopyBufferToImage2> : CopyEvent {};
template <> struct CommandEvent<&DeviceFunctions::CmdCopyImageToBuffer2> : CopyEvent {};
// clang-format on

template <>
struct CommandEvent<&DeviceFunctions::CmdCopyBuffer> : CopyEvent
{
   static bool Run(VkCommandBuffer command_buffer, VkBuffer source, VkBuffer target, uint32_t count, const VkBufferCopy* regions)
   {
      const std::vector<VkBufferCopy2> converted = ConvertAll<VkBufferCopy2>(
         regions, count, [](const VkBufferCopy& region) { return VkBufferCopy2{VK_STRUCTURE_TYPE_BUFFER_COPY_2, nullptr, region.srcOffset, region.dstOffset, region.size}; });
      const VkCopyBufferInfo2 info = {VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2, nullptr, source, target, count, converted.data()};
      return CopyEvent::Run(command_buffer, &info);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdCopyImage> : CopyEvent
{
   static bool Run(VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageCopy* regions)
   {
      const std::vector<VkImageCopy2> converted = ConvertAll<VkImageCopy2>(regions, count, [](const VkImageCopy& region) {
         return VkImageCopy2{VK_STRUCTURE_TYPE_IMAGE_COPY_2, nullptr, region.srcSubresource, region.srcOffset, region.dstSubresource, region.dstOffset, region.extent};
      });
      const VkCopyImageInfo2 info = {VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2, nullptr, source, source_layout, target, target_layout, count, converted.data()};
      return CopyEvent::Run(command_buffer, &info);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBlitImage> : CopyEvent
{
   static bool Run(VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageBlit* regions,
      VkFilter filter)
   {
      const std::vector<VkImageBlit2> converted = ConvertAll<VkImageBlit2>(regions, count, [](const VkImageBlit& region) {
         return VkImageBlit2{VK_STRUCTURE_TYPE_IMAGE_BLIT_2, nullptr, region.srcSubresource, {region.srcOffsets[0], region.srcOffsets[1]}, region.dstSubresource,
            {region.dstOffsets[0], region.dstOffsets[1]}};
      });
      const VkBlitImageInfo2 info = {VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2, nullptr, source, source_layout, target, target_layout, count, converted.data(), filter};
      return CopyEvent::Run(command_buffer, &info);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdResolveImage> : CopyEvent
{
   static bool Run(VkCommandBuffer command_buffer, VkImage source, VkImageLayout source_layout, VkImage target, VkImageLayout target_layout, uint32_t count, const VkImageResolve* regions)
   {
      const std::vector<VkImageResolve2> converted = ConvertAll<VkImageResolve2>(regions, count, [](const VkImageResolve& region) {
         return VkImageResolve2{VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2, nullptr, region.srcSubresource, region.srcOffset, region.dstSubresource, region.dstOffset, region.extent};
      });
      const VkResolveImageInfo2 info = {VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2, nullptr, source, source_layout, target, target_layout, count, converted.data()};
      return CopyEvent::Run(command_buffer, &info);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdCopyBufferToImage> : CopyEvent
{
   static bool Run(VkCommandBuffer command_buffer, VkBuffer source, VkImage target, VkImageLayout layout, uint32_t count, const VkBufferImageCopy* regions)
   {
      const std::vector<VkBufferImageCopy2> converted = Convert(regions, count);
      const VkCopyBufferToImageInfo2 info = {VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2, nullptr, source, target, layout, count, converted.data()};
      return CopyEvent::Run(command_buffer, &info);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdCopyImageToBuffer> : CopyEvent
{
   static bool Run(VkCommandBuffer command_buffer, VkImage source, VkImageLayout layout, VkBuffer target, uint32_t count, const VkBufferImageCopy* regions)
   {
      const std::vector<VkBufferImageCopy2> converted = Convert(regions, count);
      const VkCopyImageToBufferInfo2 info = {VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2, nullptr, source, layout, target, count, converted.data()};
      return CopyEvent::Run(command_buffer, &info);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdClearColorImage> : On<&Events::on_clear_image>
{
   static bool Run(VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearColorValue* color, uint32_t count, const VkImageSubresourceRange* ranges)
   {
      return Notify(&Events::on_clear_image, command_buffer, image, layout, VkClearValue{.color = *color}, ToSpan(ranges, count));
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdClearDepthStencilImage> : On<&Events::on_clear_image>
{
   static bool Run(VkCommandBuffer command_buffer, VkImage image, VkImageLayout layout, const VkClearDepthStencilValue* value, uint32_t count, const VkImageSubresourceRange* ranges)
   {
      return Notify(&Events::on_clear_image, command_buffer, image, layout, VkClearValue{.depthStencil = *value}, ToSpan(ranges, count));
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdClearAttachments> : On<&Events::on_clear_attachments>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t count, const VkClearAttachment* attachments, uint32_t rect_count, const VkClearRect* rects)
   {
      return Notify(&Events::on_clear_attachments, command_buffer, ToSpan(attachments, count), ToSpan(rects, rect_count));
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdExecuteCommands> : On<&Events::on_execute_commands>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t count, const VkCommandBuffer* secondaries)
   {
      return Notify(&Events::on_execute_commands, command_buffer, ToSpan(secondaries, count));
   }
};

// ---- Barriers and state ----

template <>
struct CommandEvent<&DeviceFunctions::CmdPipelineBarrier> : On<&Events::on_barrier>
{
   template <typename... Arguments>
   static bool Run(const Arguments&... arguments)
   {
      RunBarrier(arguments...);
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdPipelineBarrier2> : On<&Events::on_barrier>
{
   static bool Run(VkCommandBuffer command_buffer, const VkDependencyInfo* info)
   {
      Notify(&Events::on_barrier, command_buffer, *info);
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdWaitEvents> : On<&Events::on_barrier>
{
   template <typename... Barriers>
   static bool Run(VkCommandBuffer command_buffer, uint32_t, const VkEvent*, VkPipelineStageFlags from, VkPipelineStageFlags to, const Barriers&... barriers)
   {
      RunBarrier(command_buffer, from, to, 0, barriers...);
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdWaitEvents2> : On<&Events::on_barrier>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t count, const VkEvent*, const VkDependencyInfo* infos)
   {
      for (const VkDependencyInfo& info : ToSpan(infos, count))
         Notify(&Events::on_barrier, command_buffer, info);
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBindDescriptorSets> : On<&Events::on_bind_descriptor_sets>
{
   static bool Run(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets, uint32_t offset_count,
      const uint32_t* offsets)
   {
      Notify(&Events::on_bind_descriptor_sets, command_buffer, bind_point, layout, first, ToSpan(sets, count), ToSpan(offsets, offset_count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBindDescriptorSets2> : On<&Events::on_bind_descriptor_sets>
{
   static bool Run(VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR* info)
   {
      ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
         Notify(&Events::on_bind_descriptor_sets, command_buffer, bind_point, info->layout, info->firstSet, ToSpan(info->pDescriptorSets, info->descriptorSetCount),
            ToSpan(info->pDynamicOffsets, info->dynamicOffsetCount));
      });
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdPushDescriptorSet> : On<&Events::on_push_descriptors>
{
   static bool Run(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, uint32_t count, const VkWriteDescriptorSet* writes)
   {
      Notify(&Events::on_push_descriptors, command_buffer, bind_point, layout, set, ToSpan(writes, count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdPushDescriptorSet2> : On<&Events::on_push_descriptors>
{
   static bool Run(VkCommandBuffer command_buffer, const VkPushDescriptorSetInfoKHR* info)
   {
      ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
         Notify(&Events::on_push_descriptors, command_buffer, bind_point, info->layout, info->set, ToSpan(info->pDescriptorWrites, info->descriptorWriteCount));
      });
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBindDescriptorBuffersEXT> : On<&Events::on_bind_descriptor_buffers>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t count, const VkDescriptorBufferBindingInfoEXT* buffers)
   {
      Notify(&Events::on_bind_descriptor_buffers, command_buffer, ToSpan(buffers, count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetDescriptorBufferOffsetsEXT> : On<&Events::on_set_descriptor_buffer_offsets>
{
   static bool Run(VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, uint32_t count, const uint32_t* buffers,
      const VkDeviceSize* offsets)
   {
      Notify(&Events::on_set_descriptor_buffer_offsets, command_buffer, bind_point, layout, first, ToSpan(buffers, count), ToSpan(offsets, count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetDescriptorBufferOffsets2EXT> : On<&Events::on_set_descriptor_buffer_offsets>
{
   static bool Run(VkCommandBuffer command_buffer, const VkSetDescriptorBufferOffsetsInfoEXT* info)
   {
      ForEachBindPoint(info->stageFlags, [&](VkPipelineBindPoint bind_point) {
         Notify(&Events::on_set_descriptor_buffer_offsets, command_buffer, bind_point, info->layout, info->firstSet, ToSpan(info->pBufferIndices, info->setCount),
            ToSpan(info->pOffsets, info->setCount));
      });
      return false;
   }
};

template <bool HAS_SAMPLERS>
struct HeapEvent : On<&Events::on_bind_descriptor_heap>
{
   static bool Run(VkCommandBuffer command_buffer, const VkBindHeapInfoEXT* info)
   {
      Notify(&Events::on_bind_descriptor_heap, command_buffer, HAS_SAMPLERS, *info);
      return false;
   }
};

// clang-format off
template <> struct CommandEvent<&DeviceFunctions::CmdBindResourceHeapEXT> : HeapEvent<false> {};
template <> struct CommandEvent<&DeviceFunctions::CmdBindSamplerHeapEXT> : HeapEvent<true> {};
// clang-format on

template <>
struct CommandEvent<&DeviceFunctions::CmdPushConstants> : On<&Events::on_push_constants>
{
   static bool Run(VkCommandBuffer command_buffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, uint32_t size, const void* values)
   {
      Notify(&Events::on_push_constants, command_buffer, layout, stages, offset, std::span(static_cast<const std::byte*>(values), size));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdPushConstants2> : On<&Events::on_push_constants>
{
   static bool Run(VkCommandBuffer command_buffer, const VkPushConstantsInfoKHR* info)
   {
      Notify(&Events::on_push_constants, command_buffer, info->layout, info->stageFlags, info->offset, std::span(static_cast<const std::byte*>(info->pValues), info->size));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdPushDataEXT> : On<&Events::on_push_constants>
{
   static bool Run(VkCommandBuffer command_buffer, const VkPushDataInfoEXT* info)
   {
      Notify(&Events::on_push_constants, command_buffer, VkPipelineLayout(VK_NULL_HANDLE), VkShaderStageFlags(0), info->offset,
         std::span(static_cast<const std::byte*>(info->data.address), size_t(info->data.size)));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBindVertexBuffers2> : On<&Events::on_bind_vertex_buffers>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets, const VkDeviceSize* sizes, const VkDeviceSize* strides)
   {
      Notify(&Events::on_bind_vertex_buffers, command_buffer, first, ToSpan(buffers, count), ToSpan(offsets, count), ToSpan(sizes, count), ToSpan(strides, count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBindVertexBuffers> : On<&Events::on_bind_vertex_buffers>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBuffer* buffers, const VkDeviceSize* offsets)
   {
      return CommandEvent<&DeviceFunctions::CmdBindVertexBuffers2>::Run(command_buffer, first, count, buffers, offsets, nullptr, nullptr);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetVertexInputEXT> : On<&Events::on_set_vertex_input>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t binding_count, const VkVertexInputBindingDescription2EXT* bindings, uint32_t attribute_count,
      const VkVertexInputAttributeDescription2EXT* attributes)
   {
      Notify(&Events::on_set_vertex_input, command_buffer, ToSpan(bindings, binding_count), ToSpan(attributes, attribute_count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBindIndexBuffer> : On<&Events::on_bind_index_buffer>
{
   static bool Run(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type)
   {
      Notify(&Events::on_bind_index_buffer, command_buffer, buffer, offset, type);
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBindIndexBuffer2> : On<&Events::on_bind_index_buffer>
{
   static bool Run(VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize, VkIndexType type)
   {
      return CommandEvent<&DeviceFunctions::CmdBindIndexBuffer>::Run(command_buffer, buffer, offset, type);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetViewport> : On<&Events::on_set_viewports>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkViewport*& viewports)
   {
      Notify(&Events::on_set_viewports, command_buffer, first, MakeEditable(viewports, count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetViewportWithCount> : On<&Events::on_set_viewports>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t count, const VkViewport*& viewports)
   {
      return CommandEvent<&DeviceFunctions::CmdSetViewport>::Run(command_buffer, 0, count, viewports);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetScissor> : On<&Events::on_set_scissors>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkRect2D*& scissors)
   {
      Notify(&Events::on_set_scissors, command_buffer, first, MakeEditable(scissors, count));
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetScissorWithCount> : On<&Events::on_set_scissors>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t count, const VkRect2D*& scissors)
   {
      return CommandEvent<&DeviceFunctions::CmdSetScissor>::Run(command_buffer, 0, count, scissors);
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetColorBlendEnableEXT> : On<&Events::on_set_blend>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkBool32* enables)
   {
      Notify(&Events::on_set_blend, command_buffer, DynamicBlend{.first = first, .enables = ToSpan(enables, count)});
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetColorBlendEquationEXT> : On<&Events::on_set_blend>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorBlendEquationEXT* equations)
   {
      Notify(&Events::on_set_blend, command_buffer, DynamicBlend{.first = first, .equations = ToSpan(equations, count)});
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetColorWriteMaskEXT> : On<&Events::on_set_blend>
{
   static bool Run(VkCommandBuffer command_buffer, uint32_t first, uint32_t count, const VkColorComponentFlags* masks)
   {
      Notify(&Events::on_set_blend, command_buffer, DynamicBlend{.first = first, .write_masks = ToSpan(masks, count)});
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdSetBlendConstants> : On<&Events::on_set_blend>
{
   static bool Run(VkCommandBuffer command_buffer, const float* constants)
   {
      Notify(&Events::on_set_blend, command_buffer, DynamicBlend{.constants = ToSpan(constants, 4)});
      return false;
   }
};

template <auto MEMBER>
struct DepthStencilEvent : On<&Events::on_set_depth_stencil>
{
   template <typename Value>
   static bool Run(VkCommandBuffer command_buffer, Value value)
   {
      DynamicDepthStencil set;
      set.*MEMBER = value;
      Notify(&Events::on_set_depth_stencil, command_buffer, set);
      return false;
   }

   static bool Run(VkCommandBuffer command_buffer, VkStencilFaceFlags faces, uint32_t value)
   {
      DynamicDepthStencil set = {.faces = faces};
      set.*MEMBER = value;
      Notify(&Events::on_set_depth_stencil, command_buffer, set);
      return false;
   }
};

// clang-format off
template <> struct CommandEvent<&DeviceFunctions::CmdSetDepthTestEnable> : DepthStencilEvent<&DynamicDepthStencil::depth_test> {};
template <> struct CommandEvent<&DeviceFunctions::CmdSetDepthWriteEnable> : DepthStencilEvent<&DynamicDepthStencil::depth_write> {};
template <> struct CommandEvent<&DeviceFunctions::CmdSetDepthCompareOp> : DepthStencilEvent<&DynamicDepthStencil::depth_compare> {};
template <> struct CommandEvent<&DeviceFunctions::CmdSetStencilTestEnable> : DepthStencilEvent<&DynamicDepthStencil::stencil_test> {};
template <> struct CommandEvent<&DeviceFunctions::CmdSetStencilCompareMask> : DepthStencilEvent<&DynamicDepthStencil::stencil_compare_mask> {};
template <> struct CommandEvent<&DeviceFunctions::CmdSetStencilWriteMask> : DepthStencilEvent<&DynamicDepthStencil::stencil_write_mask> {};
template <> struct CommandEvent<&DeviceFunctions::CmdSetStencilReference> : DepthStencilEvent<&DynamicDepthStencil::stencil_reference> {};
// clang-format on

template <>
struct CommandEvent<&DeviceFunctions::CmdSetStencilOp> : On<&Events::on_set_depth_stencil>
{
   static bool Run(VkCommandBuffer command_buffer, VkStencilFaceFlags faces, VkStencilOp fail, VkStencilOp pass, VkStencilOp depth_fail, VkCompareOp compare)
   {
      Notify(&Events::on_set_depth_stencil, command_buffer, DynamicDepthStencil{.faces = faces, .stencil_ops = DynamicDepthStencil::StencilOps{fail, pass, depth_fail, compare}});
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBeginRenderPass> : On<&Events::on_begin_render_pass>
{
   template <typename Contents>
   static bool Run(VkCommandBuffer command_buffer, const VkRenderPassBeginInfo*& info, const Contents&)
   {
      VkRenderPassBeginInfo& edited = MakeEditable(info, 1).front();
      const std::span<VkClearValue> clear_values = MakeEditable(edited.pClearValues, edited.clearValueCount);
      Notify(&Events::on_begin_render_pass, command_buffer, edited, clear_values);
      return false;
   }
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBeginRenderPass2> : CommandEvent<&DeviceFunctions::CmdBeginRenderPass>
{
};

template <>
struct CommandEvent<&DeviceFunctions::CmdBeginRendering> : On<&Events::on_begin_rendering>
{
   static bool Run(VkCommandBuffer command_buffer, const VkRenderingInfo*& info)
   {
      VkRenderingInfo& edited = MakeEditable(info, 1).front();
      RenderingAttachments attachments = {.colors = MakeEditable(edited.pColorAttachments, edited.colorAttachmentCount)};
      thread_local VkRenderingAttachmentInfo depth, stencil;
      if (edited.pDepthAttachment)
      {
         depth = *edited.pDepthAttachment;
         edited.pDepthAttachment = attachments.depth = &depth;
      }
      if (edited.pStencilAttachment)
      {
         stencil = *edited.pStencilAttachment;
         edited.pStencilAttachment = attachments.stencil = &stencil;
      }
      Notify(&Events::on_begin_rendering, command_buffer, edited, attachments);
      return false;
   }
};
} // namespace Vulkan
} // namespace CommandEvents
} // namespace Game
} // namespace Luma
