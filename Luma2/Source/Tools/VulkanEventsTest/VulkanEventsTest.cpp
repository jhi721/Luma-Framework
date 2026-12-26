// What Game::Vulkan::Events get of each command, without a device: the registry, the scope and the reading of shaders are the test's.
// And what Luma changes of a surface's answers and a swapchain's request (Display::Swapchain::Vulkan). Exit code: the failures.

#include <algorithm>
#include <array>
#include <barrier>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "Display/Vulkan/VulkanSurface.hpp"
#include "Game/Vulkan/VulkanCommandEvents.hpp"
#include "Game/Vulkan/VulkanDrawEvents.hpp"

using namespace Luma;
using Game::CommandEvents::Vulkan::CommandEvent;
using Hooks::Vulkan::DeviceFunctions;

namespace {
Game::Vulkan::Events events;
thread_local std::string told; // What the events were given, a part each
thread_local int depth = 0;
Shaders::StageSet entry_points; // What a shader is read as
int read_shaders = 0;
int failures = 0;
bool skips = false;

template <typename... Values>
void Tell(std::format_string<Values...> format, Values&&... values)
{
   if (depth != 1)
      told += "outside Luma's scope ";
   told += std::format(format, std::forward<Values>(values)...) + ";";
}

template <typename Handle>
Handle Make(uintptr_t value)
{
   return Handle(value);
}

template <typename Handle>
uint64_t Id(Handle handle)
{
   return uint64_t(handle);
}

std::string List(const auto& values, auto&& get)
{
   std::string list;
   for (const auto& value : values)
      list += std::format("{}{}", list.empty() ? "" : ",", get(value));
   return list;
}

std::string List(const auto& values)
{
   return List(values, [](const auto& value) { return uint64_t(value); });
}

std::string ToText(const VkImageSubresourceLayers& layers) { return std::format("m{}l{}+{}", layers.mipLevel, layers.baseArrayLayer, layers.layerCount); }

std::string ToText(const VkOffset3D& offset) { return std::format("{}x{}x{}", offset.x, offset.y, offset.z); }

std::string ToText(const VkExtent3D& extent) { return std::format("{}x{}x{}", extent.width, extent.height, extent.depth); }

void Check(std::string_view name, bool skipped, std::string_view wanted)
{
   if (told != wanted || skipped != skips || depth != 0)
   {
      failures++;
      printf("  FAIL %.*s: %s'%s', not '%.*s'\n", int(name.size()), name.data(), skipped ? "skipped, " : "", told.c_str(), int(wanted.size()), wanted.data());
   }
   told.clear();
}

// Those that tell nothing but what the game gave can't skip
#define CHECK(name, can_skip, wanted, ...)                                         \
   for (const bool skip : {false, true})                                           \
   {                                                                               \
      skips = skip;                                                                \
      const bool skipped = CommandEvent<&DeviceFunctions::name>::Run(__VA_ARGS__); \
      skips = skip && can_skip;                                                    \
      Check(#name, skipped, wanted);                                               \
   }

void Expect(std::string_view what, bool right)
{
   if (right)
      return;
   failures++;
   printf("  FAIL %.*s\n", int(what.size()), what.data());
}

// What a detour's parameter is: an event that edits points it to a copy
template <typename Value>
const Value*& Parameter(const Value* game)
{
   static const Value* parameter;
   return parameter = game;
}

void SetEvents()
{
   using namespace Game::Vulkan;
   events.on_update_buffer = [](VkCommandBuffer, VkBuffer buffer, VkDeviceSize offset, std::span<const std::byte> data) {
      Tell("update {} at {}: {}", Id(buffer), offset, List(data));
      return skips;
   };
   events.on_copy = [](VkCommandBuffer, const CopyCall& call) {
      const auto image_region = [](const auto& region) {
         return std::format("{} {} > {} {} {}", ToText(region.srcSubresource), ToText(region.srcOffset), ToText(region.dstSubresource), ToText(region.dstOffset), ToText(region.extent));
      };
      const auto buffer_region = [](const VkBufferImageCopy2& region) {
         return std::format("{} {}/{} {} {} {}", region.bufferOffset, region.bufferRowLength, region.bufferImageHeight, ToText(region.imageSubresource), ToText(region.imageOffset),
            ToText(region.imageExtent));
      };
      if (const auto* buffers = std::get_if<const VkCopyBufferInfo2*>(&call))
         Tell("buffer {} > {}: {}", Id((*buffers)->srcBuffer), Id((*buffers)->dstBuffer), List(std::span((*buffers)->pRegions, (*buffers)->regionCount), [](const VkBufferCopy2& region) {
            return std::format("{}>{}+{}", region.srcOffset, region.dstOffset, region.size);
         }));
      else if (const auto* copy = std::get_if<const VkCopyImageInfo2*>(&call))
         Tell("image {}/{} > {}/{}: {}", Id((*copy)->srcImage), int((*copy)->srcImageLayout), Id((*copy)->dstImage), int((*copy)->dstImageLayout),
            List(std::span((*copy)->pRegions, (*copy)->regionCount), image_region));
      else if (const auto* resolve = std::get_if<const VkResolveImageInfo2*>(&call))
         Tell("resolve {}/{} > {}/{}: {}", Id((*resolve)->srcImage), int((*resolve)->srcImageLayout), Id((*resolve)->dstImage), int((*resolve)->dstImageLayout),
            List(std::span((*resolve)->pRegions, (*resolve)->regionCount), image_region));
      else if (const auto* blit = std::get_if<const VkBlitImageInfo2*>(&call))
         Tell("blit {}/{} > {}/{} filter {}: {}", Id((*blit)->srcImage), int((*blit)->srcImageLayout), Id((*blit)->dstImage), int((*blit)->dstImageLayout), int((*blit)->filter),
            List(std::span((*blit)->pRegions, (*blit)->regionCount), [](const VkImageBlit2& region) {
               return std::format("{} {}-{} > {} {}-{}", ToText(region.srcSubresource), ToText(region.srcOffsets[0]), ToText(region.srcOffsets[1]), ToText(region.dstSubresource),
                  ToText(region.dstOffsets[0]), ToText(region.dstOffsets[1]));
            }));
      else if (const auto* upload = std::get_if<const VkCopyBufferToImageInfo2*>(&call))
         Tell("upload {} > {}/{}: {}", Id((*upload)->srcBuffer), Id((*upload)->dstImage), int((*upload)->dstImageLayout), List(std::span((*upload)->pRegions, (*upload)->regionCount), buffer_region));
      else if (const auto* download = std::get_if<const VkCopyImageToBufferInfo2*>(&call))
         Tell("download {}/{} > {}: {}", Id((*download)->srcImage), int((*download)->srcImageLayout), Id((*download)->dstBuffer),
            List(std::span((*download)->pRegions, (*download)->regionCount), buffer_region));
      return skips;
   };
   events.on_clear_image = [](VkCommandBuffer, VkImage image, VkImageLayout layout, const VkClearValue& value, std::span<const VkImageSubresourceRange> ranges) {
      Tell("clear {}/{} {} {}: {}", Id(image), int(layout), value.color.float32[0], value.color.uint32[1], List(ranges, [](const auto& range) { return range.baseMipLevel; }));
      return skips;
   };
   events.on_clear_attachments = [](VkCommandBuffer, std::span<const VkClearAttachment> attachments, std::span<const VkClearRect> rects) {
      Tell("clear attachments {}: {}", List(attachments, [](const auto& attachment) { return attachment.colorAttachment; }), List(rects, [](const auto& rect) { return rect.rect.extent.width; }));
      return skips;
   };
   events.on_execute_commands = [](VkCommandBuffer, std::span<const VkCommandBuffer> secondaries) {
      Tell("execute {}", List(secondaries, [](VkCommandBuffer secondary) { return uint64_t(uintptr_t(secondary)); }));
      return skips;
   };
   events.on_barrier = [](VkCommandBuffer, const VkDependencyInfo& info) {
      const auto stages = [](const auto& barrier) { return std::format("{}/{}>{}/{}", barrier.srcStageMask, barrier.srcAccessMask, barrier.dstStageMask, barrier.dstAccessMask); };
      Tell("barrier {} [{}] [{}] [{}]", info.dependencyFlags, List(std::span(info.pMemoryBarriers, info.memoryBarrierCount), stages),
         List(std::span(info.pBufferMemoryBarriers, info.bufferMemoryBarrierCount), [&](const VkBufferMemoryBarrier2& barrier) {
            return std::format("{} {}>{} {}:{}+{}", stages(barrier), barrier.srcQueueFamilyIndex, barrier.dstQueueFamilyIndex, Id(barrier.buffer), barrier.offset, barrier.size);
         }),
         List(std::span(info.pImageMemoryBarriers, info.imageMemoryBarrierCount), [&](const VkImageMemoryBarrier2& barrier) {
            return std::format("{} {}>{} {}:{}>{} m{}", stages(barrier), barrier.srcQueueFamilyIndex, barrier.dstQueueFamilyIndex, Id(barrier.image), int(barrier.oldLayout),
               int(barrier.newLayout), barrier.subresourceRange.baseMipLevel);
         }));
   };
   events.on_bind_descriptor_sets = [](VkCommandBuffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, std::span<const VkDescriptorSet> sets,
                                       std::span<const uint32_t> offsets) { Tell("sets {} {} {}: {} at {}", int(bind_point), Id(layout), first, List(sets), List(offsets)); };
   events.on_push_constants = [](VkCommandBuffer, VkPipelineLayout layout, VkShaderStageFlags stages, uint32_t offset, std::span<const std::byte> data) {
      Tell("push {} {} {}: {}", Id(layout), stages, offset, List(data));
   };
   events.on_bind_vertex_buffers = [](VkCommandBuffer, uint32_t first, std::span<const VkBuffer> buffers, std::span<const VkDeviceSize> offsets, std::span<const VkDeviceSize> sizes,
                                      std::span<const VkDeviceSize> strides) {
      Tell("vertices {}: {} at {} sizes {} strides {}", first, List(buffers), List(offsets), List(sizes), List(strides));
   };
   events.on_bind_index_buffer = [](VkCommandBuffer, VkBuffer buffer, VkDeviceSize offset, VkIndexType type) { Tell("indices {} at {} type {}", Id(buffer), offset, int(type)); };
   events.on_set_vertex_input = [](VkCommandBuffer, std::span<const VkVertexInputBindingDescription2EXT> bindings, std::span<const VkVertexInputAttributeDescription2EXT> attributes) {
      Tell("vertex input {}: {}", List(bindings, [](const auto& binding) { return binding.stride; }), List(attributes, [](const auto& attribute) { return attribute.location; }));
   };
   events.on_push_descriptors = [](VkCommandBuffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t set, std::span<const VkWriteDescriptorSet> writes) {
      Tell("push set {} {} {}: {}", int(bind_point), Id(layout), set, List(writes, [](const auto& write) { return write.dstBinding; }));
   };
   events.on_bind_descriptor_buffers = [](VkCommandBuffer, std::span<const VkDescriptorBufferBindingInfoEXT> buffers) {
      Tell("descriptor buffers {}", List(buffers, [](const auto& buffer) { return buffer.address; }));
   };
   events.on_set_descriptor_buffer_offsets = [](VkCommandBuffer, VkPipelineBindPoint bind_point, VkPipelineLayout layout, uint32_t first, std::span<const uint32_t> buffers,
                                                std::span<const VkDeviceSize> offsets) { Tell("offsets {} {} {}: {} at {}", int(bind_point), Id(layout), first, List(buffers), List(offsets)); };
   events.on_bind_descriptor_heap = [](VkCommandBuffer, bool has_samplers, const VkBindHeapInfoEXT& info) { Tell("heap {} {}", has_samplers, info.heapRange.address); };
   events.on_set_blend = [](VkCommandBuffer, const DynamicBlend& blend) {
      Tell("blend {}: [{}] [{}] [{}] [{}]", blend.first, List(blend.enables), List(blend.equations, [](const auto& equation) { return int(equation.srcColorBlendFactor); }),
         List(blend.write_masks), List(blend.constants, [](float value) { return value; }));
   };
   events.on_set_depth_stencil = [](VkCommandBuffer, const DynamicDepthStencil& set) {
      std::string text;
      const auto add = [&](std::string_view name, const auto& value) {
         if (value)
            text += std::format(" {} {}", name, uint32_t(*value));
      };
      add("test", set.depth_test);
      add("write", set.depth_write);
      add("compare", set.depth_compare);
      add("stencil", set.stencil_test);
      if (set.stencil_ops)
         text += std::format(" ops {}/{}/{}/{}", int(set.stencil_ops->fail), int(set.stencil_ops->pass), int(set.stencil_ops->depth_fail), int(set.stencil_ops->compare));
      add("read mask", set.stencil_compare_mask);
      add("write mask", set.stencil_write_mask);
      add("reference", set.stencil_reference);
      Tell("depth stencil {}:{}", set.faces, text);
   };
   // These edit what they are given
   events.on_set_viewports = [](VkCommandBuffer, uint32_t first, std::span<VkViewport> viewports) {
      Tell("viewports {}: {}", first, List(viewports, [](const auto& viewport) { return viewport.width; }));
      for (VkViewport& viewport : viewports)
         viewport.width += 100.f;
   };
   events.on_set_scissors = [](VkCommandBuffer, uint32_t first, std::span<VkRect2D> scissors) {
      Tell("scissors {}: {}", first, List(scissors, [](const auto& scissor) { return scissor.extent.width; }));
      for (VkRect2D& scissor : scissors)
         scissor.extent.width += 100;
   };
   events.on_begin_render_pass = [](VkCommandBuffer, const VkRenderPassBeginInfo& info, std::span<VkClearValue> clear_values) {
      Tell("pass {}: {}", Id(info.renderPass), List(clear_values, [](const auto& value) { return value.color.uint32[0]; }));
      for (VkClearValue& value : clear_values)
         value.color.uint32[0] += 100;
   };
   events.on_begin_rendering = [](VkCommandBuffer, const VkRenderingInfo& info, const RenderingAttachments& attachments) {
      const auto id = [](const VkRenderingAttachmentInfo* attachment) { return attachment ? Id(attachment->imageView) : 0; };
      Tell("rendering {}: {} depth {} stencil {}", info.layerCount, List(attachments.colors, [](const auto& color) { return Id(color.imageView); }), id(attachments.depth), id(attachments.stencil));
      for (VkRenderingAttachmentInfo& color : attachments.colors)
         color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      if (attachments.depth)
         attachments.depth->clearValue.depthStencil.depth = 0.5f;
      if (attachments.stencil)
         attachments.stencil->clearValue.depthStencil.stencil = 9;
   };
   events.on_create_shader = [](VkDevice, ShaderStage stage, uint32_t hash, std::span<const uint8_t> code) { Tell("shader {} {} of {}", int(stage), hash, code.size()); };
   events.on_free_memory = [](VkDevice, VkDeviceMemory memory) { Tell("free {}", Id(memory)); };
   events.on_destroy_buffer = [](VkDevice, VkBuffer buffer) { Tell("destroy {}", Id(buffer)); };
}

void CheckCommands()
{
   const VkCommandBuffer commands = nullptr;
   const VkBuffer buffer = Make<VkBuffer>(11), other_buffer = Make<VkBuffer>(12);
   const VkImage image = Make<VkImage>(21), other_image = Make<VkImage>(22);
   const VkImageLayout from = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; // 6 and 7
   const VkImageSubresourceLayers layers = {VK_IMAGE_ASPECT_COLOR_BIT, 1, 2, 3}, other_layers = {VK_IMAGE_ASPECT_COLOR_BIT, 4, 5, 6};

   const std::array<uint8_t, 4> bytes = {1, 2, 3, 4};
   CHECK(CmdUpdateBuffer, true, "update 11 at 8: 1,2,3,4;", commands, buffer, 8, bytes.size(), bytes.data())
   const std::array buffer_copies = {VkBufferCopy{1, 2, 3}, VkBufferCopy{4, 5, 6}};
   CHECK(CmdCopyBuffer, true, "buffer 11 > 12: 1>2+3,4>5+6;", commands, buffer, other_buffer, 2u, buffer_copies.data())
   const VkImageCopy image_copy = {layers, {1, 2, 3}, other_layers, {4, 5, 6}, {7, 8, 9}};
   CHECK(CmdCopyImage, true, "image 21/6 > 22/7: m1l2+3 1x2x3 > m4l5+6 4x5x6 7x8x9;", commands, image, from, other_image, to, 1u, &image_copy)
   const VkImageResolve resolve = {layers, {1, 2, 3}, other_layers, {4, 5, 6}, {7, 8, 9}};
   CHECK(CmdResolveImage, true, "resolve 21/6 > 22/7: m1l2+3 1x2x3 > m4l5+6 4x5x6 7x8x9;", commands, image, from, other_image, to, 1u, &resolve)
   const VkImageBlit blit = {layers, {{1, 2, 3}, {4, 5, 6}}, other_layers, {{7, 8, 9}, {10, 11, 12}}};
   CHECK(CmdBlitImage, true, "blit 21/6 > 22/7 filter 1: m1l2+3 1x2x3-4x5x6 > m4l5+6 7x8x9-10x11x12;", commands, image, from, other_image, to, 1u, &blit, VK_FILTER_LINEAR)
   const VkBufferImageCopy region = {1, 2, 3, layers, {4, 5, 6}, {7, 8, 9}};
   CHECK(CmdCopyBufferToImage, true, "upload 11 > 21/7: 1 2/3 m1l2+3 4x5x6 7x8x9;", commands, buffer, image, to, 1u, &region)
   CHECK(CmdCopyImageToBuffer, true, "download 21/6 > 11: 1 2/3 m1l2+3 4x5x6 7x8x9;", commands, image, from, buffer, 1u, &region)
   const VkBufferCopy2 buffer_copy2 = {VK_STRUCTURE_TYPE_BUFFER_COPY_2, nullptr, 1, 2, 3};
   const VkCopyBufferInfo2 copy2 = {VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2, nullptr, buffer, other_buffer, 1, &buffer_copy2};
   CHECK(CmdCopyBuffer2, true, "buffer 11 > 12: 1>2+3;", commands, &copy2)

   const VkClearColorValue color = {.float32 = {0.5f, 0.f, 0.f, 0.f}};
   const VkClearDepthStencilValue depth_stencil = {0.25f, 7};
   const std::array ranges = {VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 3, 1, 0, 1}, VkImageSubresourceRange{VK_IMAGE_ASPECT_COLOR_BIT, 5, 1, 0, 1}};
   CHECK(CmdClearColorImage, true, "clear 21/7 0.5 0: 3,5;", commands, image, to, &color, 2u, ranges.data())
   CHECK(CmdClearDepthStencilImage, true, "clear 21/7 0.25 7: 3;", commands, image, to, &depth_stencil, 1u, ranges.data())
   const VkClearAttachment attachment = {VK_IMAGE_ASPECT_COLOR_BIT, 3, {}};
   const std::array rects = {VkClearRect{{{}, {10, 1}}, 0, 1}, VkClearRect{{{}, {20, 1}}, 0, 1}};
   CHECK(CmdClearAttachments, true, "clear attachments 3: 10,20;", commands, 1u, &attachment, 2u, rects.data())
   const std::array secondaries = {Make<VkCommandBuffer>(31), Make<VkCommandBuffer>(32)};
   CHECK(CmdExecuteCommands, true, "execute 31,32;", commands, 2u, secondaries.data())

   const VkMemoryBarrier memory = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, 1, 2};
   const VkBufferMemoryBarrier buffer_barrier = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, 3, 4, 5, 6, buffer, 7, 8};
   const VkImageMemoryBarrier image_barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 9, 10, from, to, 11, 12, image, ranges[0]};
   constexpr std::string_view BARRIERS = "[16/1>32/2] [16/3>32/4 5>6 11:7+8] [16/9>32/10 11>12 21:6>7 m3];";
   CHECK(CmdPipelineBarrier, false, std::format("barrier 1 {}", BARRIERS), commands, 16u, 32u, 1u, 1u, &memory, 1u, &buffer_barrier, 1u, &image_barrier)
   CHECK(CmdPipelineBarrier, false, "barrier 0 [16/0>32/0] [] [];", commands, 16u, 32u, 0u, 0u, static_cast<const VkMemoryBarrier*>(nullptr), 0u,
      static_cast<const VkBufferMemoryBarrier*>(nullptr), 0u, static_cast<const VkImageMemoryBarrier*>(nullptr))
   CHECK(CmdWaitEvents, false, std::format("barrier 0 {}", BARRIERS), commands, 0u, nullptr, 16u, 32u, 1u, &memory, 1u, &buffer_barrier, 1u, &image_barrier)
   const std::array dependencies = {VkDependencyInfo{.dependencyFlags = 1}, VkDependencyInfo{.dependencyFlags = 2}};
   CHECK(CmdPipelineBarrier2, false, "barrier 1 [] [] [];", commands, dependencies.data())
   CHECK(CmdWaitEvents2, false, "barrier 1 [] [] [];barrier 2 [] [] [];", commands, 2u, nullptr, dependencies.data())

   const VkPipelineLayout layout = Make<VkPipelineLayout>(41);
   const std::array sets = {Make<VkDescriptorSet>(51), Make<VkDescriptorSet>(52)};
   const uint32_t offset = 256;
   CHECK(CmdBindDescriptorSets, false, "sets 0 41 1: 51,52 at 256;", commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1u, 2u, sets.data(), 1u, &offset)
   const VkBindDescriptorSetsInfoKHR bind = {VK_STRUCTURE_TYPE_BIND_DESCRIPTOR_SETS_INFO_KHR, nullptr, VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, layout, 0, 1, sets.data(), 0, nullptr};
   CHECK(CmdBindDescriptorSets2, false, "sets 1 41 0: 51 at ;sets 0 41 0: 51 at ;", commands, &bind)
   CHECK(CmdPushConstants, false, "push 41 16 4: 1,2,3,4;", commands, layout, 16u, 4u, 4u, bytes.data())
   const VkPushConstantsInfoKHR push = {VK_STRUCTURE_TYPE_PUSH_CONSTANTS_INFO_KHR, nullptr, layout, 16, 4, 2, bytes.data()};
   CHECK(CmdPushConstants2, false, "push 41 16 4: 1,2;", commands, &push)
   VkPushDataInfoEXT data = {.offset = 8};
   data.data.address = bytes.data();
   data.data.size = 3;
   CHECK(CmdPushDataEXT, false, "push 0 0 8: 1,2,3;", commands, &data)

   const std::array buffers = {buffer, other_buffer};
   const std::array<VkDeviceSize, 2> offsets = {1, 2}, sizes = {3, 4}, strides = {5, 6};
   CHECK(CmdBindVertexBuffers, false, "vertices 1: 11,12 at 1,2 sizes  strides ;", commands, 1u, 2u, buffers.data(), offsets.data())
   CHECK(CmdBindVertexBuffers2, false, "vertices 1: 11,12 at 1,2 sizes 3,4 strides 5,6;", commands, 1u, 2u, buffers.data(), offsets.data(), sizes.data(), strides.data())
   CHECK(CmdBindIndexBuffer, false, "indices 11 at 128 type 1;", commands, buffer, 128, VK_INDEX_TYPE_UINT32)
   CHECK(CmdBindIndexBuffer2, false, "indices 11 at 128 type 1;", commands, buffer, 128, 64, VK_INDEX_TYPE_UINT32)
   const std::array vertex_bindings = {VkVertexInputBindingDescription2EXT{.stride = 12}, VkVertexInputBindingDescription2EXT{.stride = 16}};
   const VkVertexInputAttributeDescription2EXT attribute = {.location = 3};
   CHECK(CmdSetVertexInputEXT, false, "vertex input 12,16: 3;", commands, 2u, vertex_bindings.data(), 1u, &attribute)
   CHECK(CmdSetVertexInputEXT, false, "vertex input : ;", commands, 0u, nullptr, 0u, nullptr)
   const std::array viewports = {VkViewport{.width = 10}, VkViewport{.width = 20}};
   const std::array scissors = {rects[0].rect, rects[1].rect};
   CHECK(CmdSetViewport, false, "viewports 3: 10,20;", commands, 3u, 2u, Parameter(viewports.data()))
   CHECK(CmdSetViewportWithCount, false, "viewports 0: 10,20;", commands, 2u, Parameter(viewports.data()))
   CHECK(CmdSetScissor, false, "scissors 3: 10,20;", commands, 3u, 2u, Parameter(scissors.data()))
   CHECK(CmdSetScissorWithCount, false, "scissors 0: 10;", commands, 1u, Parameter(scissors.data()))
   const VkRenderPassBeginInfo pass = {.renderPass = Make<VkRenderPass>(61)};
   const VkSubpassBeginInfo subpass = {};
   CHECK(CmdBeginRenderPass, false, "pass 61: ;", commands, Parameter(&pass), VK_SUBPASS_CONTENTS_INLINE)
   CHECK(CmdBeginRenderPass2, false, "pass 61: ;", commands, Parameter(&pass), &subpass)
   const VkRenderingInfo rendering = {.layerCount = 2};
   CHECK(CmdBeginRendering, false, "rendering 2:  depth 0 stencil 0;", commands, Parameter(&rendering))

   const std::array writes = {VkWriteDescriptorSet{.dstBinding = 3}, VkWriteDescriptorSet{.dstBinding = 5}};
   CHECK(CmdPushDescriptorSet, false, "push set 1 41 2: 3,5;", commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 2u, 2u, writes.data())
   const VkPushDescriptorSetInfoKHR pushed = {.stageFlags = VK_SHADER_STAGE_ALL, .layout = layout, .set = 2, .descriptorWriteCount = 1, .pDescriptorWrites = writes.data()};
   CHECK(CmdPushDescriptorSet2, false, "push set 1 41 2: 3;push set 0 41 2: 3;", commands, &pushed)
   const std::array descriptor_buffers = {VkDescriptorBufferBindingInfoEXT{.address = 4096}, VkDescriptorBufferBindingInfoEXT{.address = 8192}};
   CHECK(CmdBindDescriptorBuffersEXT, false, "descriptor buffers 4096,8192;", commands, 2u, descriptor_buffers.data())
   const std::array<uint32_t, 2> indices = {1, 0};
   CHECK(CmdSetDescriptorBufferOffsetsEXT, false, "offsets 0 41 1: 1,0 at 1,2;", commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1u, 2u, indices.data(), offsets.data())
   const VkSetDescriptorBufferOffsetsInfoEXT set_offsets = {
      .stageFlags = VK_SHADER_STAGE_ALL, .layout = layout, .firstSet = 1, .setCount = 1, .pBufferIndices = indices.data(), .pOffsets = offsets.data()};
   CHECK(CmdSetDescriptorBufferOffsets2EXT, false, "offsets 1 41 1: 1 at 1;offsets 0 41 1: 1 at 1;", commands, &set_offsets)
   VkBindHeapInfoEXT heap = {};
   heap.heapRange.address = 4096;
   CHECK(CmdBindResourceHeapEXT, false, "heap false 4096;", commands, &heap)
   CHECK(CmdBindSamplerHeapEXT, false, "heap true 4096;", commands, &heap)

   const std::array<VkBool32, 2> enables = {VK_TRUE, VK_FALSE};
   CHECK(CmdSetColorBlendEnableEXT, false, "blend 1: [1,0] [] [] [];", commands, 1u, 2u, enables.data())
   const VkColorBlendEquationEXT equation = {.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA};
   CHECK(CmdSetColorBlendEquationEXT, false, "blend 1: [] [6] [] [];", commands, 1u, 1u, &equation)
   const VkColorComponentFlags write_mask = 7;
   CHECK(CmdSetColorWriteMaskEXT, false, "blend 1: [] [] [7] [];", commands, 1u, 1u, &write_mask)
   const std::array blend_constants = {1.f, 2.f, 3.f, 4.f};
   CHECK(CmdSetBlendConstants, false, "blend 0: [] [] [] [1,2,3,4];", commands, blend_constants.data())
   CHECK(CmdSetDepthTestEnable, false, "depth stencil 0: test 1;", commands, VK_TRUE)
   CHECK(CmdSetDepthWriteEnable, false, "depth stencil 0: write 0;", commands, VK_FALSE)
   CHECK(CmdSetDepthCompareOp, false, "depth stencil 0: compare 4;", commands, VK_COMPARE_OP_GREATER)
   CHECK(CmdSetStencilTestEnable, false, "depth stencil 0: stencil 1;", commands, VK_TRUE)
   CHECK(CmdSetStencilOp, false, "depth stencil 1: ops 1/2/3/4;", commands, VkStencilFaceFlags(VK_STENCIL_FACE_FRONT_BIT), VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE,
      VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_COMPARE_OP_GREATER)
   CHECK(CmdSetStencilCompareMask, false, "depth stencil 2: read mask 5;", commands, VkStencilFaceFlags(VK_STENCIL_FACE_BACK_BIT), 5u)
   CHECK(CmdSetStencilWriteMask, false, "depth stencil 3: write mask 6;", commands, VkStencilFaceFlags(VK_STENCIL_FACE_FRONT_AND_BACK), 6u)
   CHECK(CmdSetStencilReference, false, "depth stencil 3: reference 7;", commands, VkStencilFaceFlags(VK_STENCIL_FACE_FRONT_AND_BACK), 7u)
   const VkDevice device = nullptr;
   CHECK(FreeMemory, false, "free 71;", device, Make<VkDeviceMemory>(71), nullptr)
   CHECK(DestroyBuffer, false, "destroy 11;", device, buffer, nullptr)
}

// The command gets the edited copy, and what the game gave stays as it was
void CheckEdits()
{
   const VkCommandBuffer commands = nullptr;
   const std::array viewports = {VkViewport{.width = 10}, VkViewport{.width = 20}};
   const VkViewport* viewport = viewports.data();
   CommandEvent<&DeviceFunctions::CmdSetViewport>::Run(commands, 0u, 2u, viewport);
   Expect("edited viewports", viewport != viewports.data() && viewport[0].width == 110.f && viewport[1].width == 120.f && viewports[0].width == 10.f);
   viewport = nullptr;
   CommandEvent<&DeviceFunctions::CmdSetViewportWithCount>::Run(commands, 0u, viewport);
   Expect("no viewports", viewport == nullptr);
   const VkRect2D rect = {{}, {10, 1}};
   const VkRect2D* scissor = &rect;
   CommandEvent<&DeviceFunctions::CmdSetScissorWithCount>::Run(commands, 1u, scissor);
   Expect("an edited scissor", scissor != &rect && scissor->extent.width == 110 && rect.extent.width == 10);

   told.clear();
   const std::array clears = {VkClearValue{.color = {.uint32 = {1}}}, VkClearValue{.color = {.uint32 = {2}}}};
   const VkRenderPassBeginInfo game_pass = {.renderPass = Make<VkRenderPass>(61), .clearValueCount = 2, .pClearValues = clears.data()};
   const VkRenderPassBeginInfo* pass = &game_pass;
   CommandEvent<&DeviceFunctions::CmdBeginRenderPass>::Run(commands, pass, VK_SUBPASS_CONTENTS_INLINE);
   Expect("what a render pass' clears are told as", told == "pass 61: 1,2;");
   Expect("edited clear values", pass != &game_pass && pass->renderPass == game_pass.renderPass && pass->clearValueCount == 2 && pass->pClearValues[0].color.uint32[0] == 101 && pass->pClearValues[1].color.uint32[0] == 102 && clears[0].color.uint32[0] == 1 && game_pass.pClearValues == clears.data());

   told.clear();
   const std::array colors = {VkRenderingAttachmentInfo{.imageView = Make<VkImageView>(1)}, VkRenderingAttachmentInfo{.imageView = Make<VkImageView>(2)}};
   const VkRenderingAttachmentInfo depth = {.imageView = Make<VkImageView>(3)}, stencil = {.imageView = Make<VkImageView>(4)};
   const VkRenderingInfo game_rendering = {.layerCount = 1, .colorAttachmentCount = 2, .pColorAttachments = colors.data(), .pDepthAttachment = &depth, .pStencilAttachment = &stencil};
   const VkRenderingInfo* rendering = &game_rendering;
   CommandEvent<&DeviceFunctions::CmdBeginRendering>::Run(commands, rendering);
   Expect("what a rendering's targets are told as", told == "rendering 1: 1,2 depth 3 stencil 4;");
   Expect("edited load ops", rendering != &game_rendering && rendering->pColorAttachments[1].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR && Id(rendering->pColorAttachments[1].imageView) == 2 && colors[1].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
   Expect("an edited depth clear", rendering->pDepthAttachment->clearValue.depthStencil.depth == 0.5f && rendering->pDepthAttachment->clearValue.depthStencil.stencil == 0 && depth.clearValue.depthStencil.depth == 0.f);
   Expect("an edited stencil clear", rendering->pStencilAttachment->clearValue.depthStencil.stencil == 9 && Id(rendering->pStencilAttachment->imageView) == 4 && stencil.clearValue.depthStencil.stencil == 0);
   told.clear();
}

// Games record on several threads: each one's edits are its own while the others run the same events
void CheckThreads()
{
   constexpr uint32_t THREADS = 8;
   std::barrier step(THREADS);
   std::array<bool, THREADS> right = {};
   {
      std::vector<std::jthread> threads;
      for (uint32_t i = 0; i < THREADS; i++)
         threads.emplace_back([&, i] {
            const VkCommandBuffer commands = nullptr;
            const VkViewport game = {.width = float(i)};
            const VkViewport* viewport = &game;
            const VkRenderingAttachmentInfo depth = {.imageView = Make<VkImageView>(i + 1)};
            const VkRenderingInfo info = {.layerCount = i, .pDepthAttachment = &depth};
            const VkRenderingInfo* rendering = &info;
            step.arrive_and_wait();
            CommandEvent<&DeviceFunctions::CmdSetViewport>::Run(commands, 0u, 1u, viewport);
            CommandEvent<&DeviceFunctions::CmdBeginRendering>::Run(commands, rendering);
            // All of them have run theirs
            step.arrive_and_wait();
            right[i] = viewport->width == float(i) + 100.f && rendering->layerCount == i && Id(rendering->pDepthAttachment->imageView) == i + 1 &&
               told == std::format("viewports 0: {};rendering {}:  depth {} stencil 0;", i, i, i + 1);
         });
   }
   for (uint32_t i = 0; i < THREADS; i++)
      Expect(std::format("the events of thread {}", i), right[i]);
}

void CheckShaders()
{
   using Game::CommandEvents::Vulkan::NotifyShader;
   const std::array<uint32_t, 2> code = {0x01020304, 1};
   const VkShaderModuleCreateInfo info = {.codeSize = sizeof(code), .pCode = code.data()};
   entry_points.Set(ShaderStage::Vertex);
   entry_points.Set(ShaderStage::Pixel);
   NotifyShader(nullptr, info);
   Check("a module with two entry points", false, std::format("shader {} 11 of 8;shader {} 11 of 8;", int(ShaderStage::Vertex), int(ShaderStage::Pixel)));
   NotifyShader(nullptr, info, ShaderStage::Pixel);
   Check("the code of a stage", false, std::format("shader {} 11 of 8;", int(ShaderStage::Pixel)));
   entry_points = {};
   NotifyShader(nullptr, info);
   Check("code of no stage", false, "");
   read_shaders = 0;
   const auto callback = std::exchange(events.on_create_shader, nullptr);
   NotifyShader(nullptr, info);
   Expect("code that nothing wants isn't read", read_shaders == 0);
   events.on_create_shader = callback;
}

void CheckDraws()
{
   using Game::DrawEvents::Vulkan::GetDraw;
   Expect("a draw is one", GetDraw({.count = 3, .instances = 2}).draw_count == 1);
   const Game::Vulkan::DrawCall multi = GetDraw({.indexed = true, .count = 6, .instances = 2, .first = 9, .base_vertex = -4, .draws = 5});
   Expect("a multi draw tells how many it is, and the first one", multi.draw_count == 5 && multi.vertex_or_index_count == 6 && multi.start_vertex_or_index == 9 && multi.base_vertex == -4);
   Expect("an indirect draw's counts aren't known", GetDraw({.indirect = true, .draws = 5}).draw_count == 0);
}

// How many of the functions Luma can hook the events need
size_t CountNeeded()
{
   size_t count = 0;
#define LUMA_COUNT_NEEDED(group, name) count += CommandEvent<&DeviceFunctions::name>::IsNeeded();
   LUMA_VULKAN_HOOKED_FUNCTIONS(LUMA_COUNT_NEEDED)
#undef LUMA_COUNT_NEEDED
   return count;
}

void CheckNeeded()
{
   const auto check = [](std::string_view name, size_t wanted, auto&& set) {
      events = {};
      set();
      if (const size_t count = CountNeeded(); count != wanted)
      {
         failures++;
         printf("  FAIL %.*s needs %zu functions, not %zu\n", int(name.size()), name.data(), count, wanted);
      }
   };
   check("nothing", 0, [] {});
   check("on_map", 2, [] { events.on_map = [](VkDevice, VkDeviceMemory, VkDeviceSize, VkDeviceSize, void*) {}; });
   check("on_unmap", 2, [] { events.on_unmap = [](VkDevice, VkDeviceMemory) {}; });
   check("on_submit", 2, [] { events.on_submit = [](VkQueue, std::span<const VkCommandBuffer>) {}; });
   check("on_copy", 12, [] { events.on_copy = [](VkCommandBuffer, const Game::Vulkan::CopyCall&) { return false; }; });
   check("on_clear_image", 2, [] { events.on_clear_image = [](VkCommandBuffer, VkImage, VkImageLayout, const VkClearValue&, std::span<const VkImageSubresourceRange>) { return false; }; });
   check("on_barrier", 4, [] { events.on_barrier = [](VkCommandBuffer, const VkDependencyInfo&) {}; });
   check("on_push_constants", 3, [] { events.on_push_constants = [](VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, std::span<const std::byte>) {}; });
   check("on_end_pass", 4, [] { events.on_end_pass = [](VkCommandBuffer) {}; });
   check("on_create_image", 2, [] { events.on_create_image = [](VkDevice, VkImageCreateInfo&) {}; });
   check("on_init_image", 1, [] { events.on_init_image = [](VkDevice, const VkImageCreateInfo&, VkImage) {}; });
   check("on_create_buffer", 2, [] { events.on_create_buffer = [](VkDevice, VkBufferCreateInfo&) {}; });
   check("on_init_buffer", 1, [] { events.on_init_buffer = [](VkDevice, const VkBufferCreateInfo&, VkBuffer) {}; });
   check("on_begin_command_buffer", 1, [] { events.on_begin_command_buffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo&) {}; });
   check("on_set_vertex_input", 1, [] { events.on_set_vertex_input = [](VkCommandBuffer, std::span<const VkVertexInputBindingDescription2EXT>, std::span<const VkVertexInputAttributeDescription2EXT>) {}; });
   check("on_create_sampler", 2, [] { events.on_create_sampler = [](VkDevice, VkSamplerCreateInfo&) {}; });
   check("on_set_viewports", 2, [] { events.on_set_viewports = [](VkCommandBuffer, uint32_t, std::span<VkViewport>) {}; });
   check("on_begin_render_pass", 2, [] { events.on_begin_render_pass = [](VkCommandBuffer, const VkRenderPassBeginInfo&, std::span<VkClearValue>) {}; });
   check("on_begin_rendering", 1, [] { events.on_begin_rendering = [](VkCommandBuffer, const VkRenderingInfo&, const Game::Vulkan::RenderingAttachments&) {}; });
   check("on_end_command_buffer", 1, [] { events.on_end_command_buffer = [](VkCommandBuffer) {}; });
   check("on_push_descriptors", 4, [] { events.on_push_descriptors = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, std::span<const VkWriteDescriptorSet>) {}; });
   check("on_bind_descriptor_buffers", 1, [] { events.on_bind_descriptor_buffers = [](VkCommandBuffer, std::span<const VkDescriptorBufferBindingInfoEXT>) {}; });
   check("on_set_descriptor_buffer_offsets", 2, [] {
      events.on_set_descriptor_buffer_offsets = [](VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout, uint32_t, std::span<const uint32_t>, std::span<const VkDeviceSize>) {};
   });
   check("on_bind_descriptor_heap", 2, [] { events.on_bind_descriptor_heap = [](VkCommandBuffer, bool, const VkBindHeapInfoEXT&) {}; });
   check("on_set_blend", 4, [] { events.on_set_blend = [](VkCommandBuffer, const Game::Vulkan::DynamicBlend&) {}; });
   check("on_set_depth_stencil", 8, [] { events.on_set_depth_stencil = [](VkCommandBuffer, const Game::Vulkan::DynamicDepthStencil&) {}; });
   check("on_create_shader", 4, [] { events.on_create_shader = [](VkDevice, ShaderStage, uint32_t, std::span<const uint8_t>) {}; });
   check("on_create_graphics_pipeline", 1, [] { events.on_create_graphics_pipeline = [](VkDevice, VkGraphicsPipelineCreateInfo&, const Game::Vulkan::ShaderHashes&, Utils::Vulkan::Arena&) {}; });
   check("on_init_graphics_pipeline", 1, [] { events.on_init_graphics_pipeline = [](VkDevice, const VkGraphicsPipelineCreateInfo&, const Game::Vulkan::ShaderHashes&, VkPipeline) {}; });
   check("on_init_compute_pipeline", 1, [] { events.on_init_compute_pipeline = [](VkDevice, const VkComputePipelineCreateInfo&, uint32_t, VkPipeline) {}; });
   check("on_destroy_pipeline", 1, [] { events.on_destroy_pipeline = [](VkDevice, VkPipeline) {}; });
   check("on_init_shader_object", 1, [] { events.on_init_shader_object = [](VkDevice, const VkShaderCreateInfoEXT&, uint32_t, VkShaderEXT) {}; });
   check("on_destroy_shader_object", 1, [] { events.on_destroy_shader_object = [](VkDevice, VkShaderEXT) {}; });
   check("on_bind_buffer_memory", 2, [] { events.on_bind_buffer_memory = [](VkDevice, VkBuffer, VkDeviceMemory, VkDeviceSize) {}; });
}

void CheckSurface()
{
   using namespace Display::Swapchain::Vulkan;
   constexpr VkSurfaceFormatKHR SDR = {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR}, WIDE = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_DISPLAY_P3_NONLINEAR_EXT};
   constexpr VkSurfaceFormatKHR HDR10 = {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT}, SCRGB = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT};
   const auto query = [](std::vector<VkSurfaceFormatKHR> all) {
      return [all](uint32_t* count, VkSurfaceFormatKHR* formats) {
         if (formats)
            std::copy_n(all.begin(), *count, formats);
         *count = uint32_t(all.size());
         return VK_SUCCESS;
      };
   };
   const auto is_same = [](const VkSurfaceFormatKHR& a, const VkSurfaceFormatKHR& b) { return a.format == b.format && a.colorSpace == b.colorSpace; };
   uint32_t count = 99;
   VkSurfaceFormatKHR formats[4] = {};
   Expect("the count without HDR", GetSdrFormats<VkSurfaceFormatKHR>(query({HDR10, SDR, SCRGB, WIDE}), &count, nullptr) == VK_SUCCESS && count == 2);
   count = 4;
   Expect("the formats without HDR, in their order", GetSdrFormats(query({HDR10, SDR, SCRGB, WIDE}), &count, formats) == VK_SUCCESS && count == 2 && is_same(formats[0], SDR) && is_same(formats[1], WIDE));
   count = 1;
   formats[1] = HDR10;
   Expect("fewer formats than there are", GetSdrFormats(query({HDR10, SDR, SCRGB, WIDE}), &count, formats) == VK_INCOMPLETE && count == 1 && is_same(formats[0], SDR) && is_same(formats[1], HDR10));
   count = 4;
   Expect("a surface that only has HDR", GetSdrFormats(query({HDR10, SCRGB}), &count, formats) == VK_SUCCESS && count == 2 && is_same(formats[0], HDR10));
   count = 4;
   Expect("an error of the driver", GetSdrFormats([](uint32_t*, VkSurfaceFormatKHR*) { return VK_ERROR_SURFACE_LOST_KHR; }, &count, formats) == VK_ERROR_SURFACE_LOST_KHR && count == 4);
   int chained = 0;
   VkSurfaceFormat2KHR format2 = {.sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR, .pNext = &chained};
   count = 1;
   const VkResult result2 = GetSdrFormats(
      [&](uint32_t* all, VkSurfaceFormat2KHR* found) {
         *all = 2;
         Expect("the structures the driver fills", !found || (found[1].sType == VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR && !found[1].pNext));
         if (found)
            found[0].surfaceFormat = HDR10, found[1].surfaceFormat = SDR;
         return VK_SUCCESS;
      },
      &count, &format2);
   Expect("the newer function's formats", result2 == VK_SUCCESS && count == 1 && is_same(format2.surfaceFormat, SDR) && format2.pNext == &chained);

   constexpr VkPresentModeKHR FIFO = VK_PRESENT_MODE_FIFO_KHR, RELAXED = VK_PRESENT_MODE_FIFO_RELAXED_KHR, MAILBOX = VK_PRESENT_MODE_MAILBOX_KHR, IMMEDIATE = VK_PRESENT_MODE_IMMEDIATE_KHR;
   constexpr VkPresentModeKHR ALL[] = {FIFO, RELAXED, MAILBOX, IMMEDIATE}, LEAST[] = {FIFO};
   Expect("a present mode with tearing", FindPresentMode(FIFO, true, ALL) == IMMEDIATE && FindPresentMode(MAILBOX, true, ALL) == IMMEDIATE);
   Expect("tearing the surface doesn't have", FindPresentMode(FIFO, true, LEAST) == FIFO);
   Expect("a present mode that fits", FindPresentMode(IMMEDIATE, true, LEAST) == IMMEDIATE && FindPresentMode(RELAXED, true, ALL) == RELAXED && FindPresentMode(MAILBOX, false, LEAST) == MAILBOX);
   Expect("a present mode without tearing", FindPresentMode(IMMEDIATE, false, ALL) == MAILBOX && FindPresentMode(IMMEDIATE, false, LEAST) == FIFO && FindPresentMode(RELAXED, false, ALL) == FIFO);

   const auto is_extent = [](VkExtent2D extent, uint32_t width, uint32_t height) { return extent.width == width && extent.height == height; };
   constexpr VkExtent2D NONE = {1, 1}, MOST = {UINT32_MAX - 1, UINT32_MAX - 1};
   Expect("a scaled extent", is_extent(ScaleExtent({1920, 1080}, 1.5f, NONE, MOST), 2880, 1620) && is_extent(ScaleExtent({1920, 1080}, 0.25f, NONE, MOST), 480, 270));
   Expect("within the surface's", is_extent(ScaleExtent({1920, 1080}, 2.f, NONE, {2560, 1440}), 2560, 1440) && is_extent(ScaleExtent({1920, 1080}, 0.25f, {640, 360}, MOST), 640, 360) && is_extent(ScaleExtent({1, 1}, 0.25f, {}, {}), 1, 1) && is_extent(ScaleExtent({1920, 1080}, 0.5f, {UINT32_MAX, UINT32_MAX}, {UINT32_MAX, UINT32_MAX}), 960, 540));

   const DEVMODEW desktop = {.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY, .dmBitsPerPel = 32, .dmPelsWidth = 3840, .dmPelsHeight = 2160, .dmDisplayFrequency = 240};
   const auto with = [&](DWORD DEVMODEW::* value, DWORD other) {
      DEVMODEW mode = desktop;
      mode.*value = other;
      return mode;
   };
   Expect("the desktop's mode", !IsFullscreenMode(desktop, desktop, CDS_FULLSCREEN));
   Expect("another mode for the game", IsFullscreenMode(with(&DEVMODEW::dmPelsWidth, 1920), desktop, CDS_FULLSCREEN) && IsFullscreenMode(with(&DEVMODEW::dmPelsHeight, 1080), desktop, 0) && IsFullscreenMode(with(&DEVMODEW::dmDisplayFrequency, 60), desktop, CDS_FULLSCREEN));
   Expect("a mode that names nothing else", !IsFullscreenMode(with(&DEVMODEW::dmDisplayFrequency, 1), desktop, CDS_FULLSCREEN) && !IsFullscreenMode({.dmPelsWidth = 1920}, desktop, CDS_FULLSCREEN));
   Expect("a test of a mode, and one for the registry", !IsFullscreenMode(with(&DEVMODEW::dmPelsWidth, 1920), desktop, CDS_TEST) && !IsFullscreenMode(with(&DEVMODEW::dmPelsWidth, 1920), desktop, CDS_UPDATEREGISTRY));
}
} // namespace

namespace Luma {
const Game::Vulkan::Events& Game::Registry::GetVulkanEvents()
{
   return events;
}

std::optional<Shaders::Spirv::Module> Shaders::Spirv::Reflect(std::span<const uint8_t>, std::optional<ShaderStage>)
{
   read_shaders++;
   return entry_points.Any() ? std::optional(Module{.stages = entry_points}) : std::nullopt;
}

// The sum
uint32_t Utils::Hash::CRC32(std::span<const uint8_t> data, uint32_t previous)
{
   read_shaders++;
   for (const uint8_t value : data)
      previous += value;
   return previous;
}

Hooks::Scope::Guard::Guard()
{
   depth++;
}

Hooks::Scope::Guard::~Guard()
{
   depth--;
}
} // namespace Luma

int main()
{
   SetEvents();
   CheckCommands();
   CheckEdits();
   CheckThreads();
   CheckShaders();
   CheckDraws();
   CheckNeeded();
   CheckSurface();
   printf("  %d failures\n", failures);
   return failures;
}
