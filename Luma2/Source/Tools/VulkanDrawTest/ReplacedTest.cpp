// Replaced shaders that read Luma's cbuffers, between calls of the game's own that keep the sets and constants of the one before. AMD's driver loses a set
// that was bound through a shorter layout than the pipeline's, however compatible, and the GPU faults: there every set is to be bound through the layout of
// the pipeline that reads it, and on other drivers none is to be bound again. No validation layer minds, so PresentLayer.cpp looks for it. With
// LUMA_LAYER_AMD_DRIVER any driver passes for AMD's. The game's shaders write 3, Luma's 2.
// Usage: ReplacedTest.exe nvidia|amd <the module's vulkan-1.dll> [passes]. "passes": the module has events too, and passes of Luma's at one of them.
// Otherwise it's a mod that only replaces shaders. Exit code: the failures.

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <format>
#include <functional>
#include <span>
#include <string>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "PresentLayer.hpp"
#include "Tracking.hpp"

namespace {
// clang-format off
#define VK_REPLACED_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdPushDescriptorSetKHR) X(vkCmdCopyBuffer)
// clang-format on
VK_REPLACED_FUNCTIONS(DECLARE)

constexpr uint32_t CALLS = 3, STRIP = 4; // Texels a draw fills
constexpr std::array<uint32_t, CALLS> WANTED = {2, 3, 2}; // A replaced shader, the game's, the replaced one
constexpr VkFormat TARGET_FORMAT = VK_FORMAT_R32_UINT;
constexpr uint32_t OFFSET = 256; // Of the sets' data in their buffers

template <typename Function>
Function Get(HMODULE module, const char* name)
{
   const auto function = reinterpret_cast<Function>(GetProcAddress(module, name));
   if (!function)
      Fail(name, 0);
   return function;
}

struct Case
{
   const char* name;
   VkPipelineLayout layout;
   std::function<void(VkCommandBuffer)> bind;
   const char* vertex = nullptr; // A dispatch without one
   bool has_set = true;
   bool indexed = false;
   bool secondary = false;
   bool pass = false; // One of Luma's runs after the first call
};

struct Test
{
   std::array<VkPipeline, CALLS> CreatePipelines(const Case& tried) const
   {
      const auto create = [&](const char* compute, const char* pixel) {
         if (!tried.vertex)
            return CreateComputePipeline(tried.layout, LoadShader(compute), compute);
         constexpr VkPipelineRenderingCreateInfo RENDERING = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &TARGET_FORMAT};
         GraphicsPipelineState state(tried.layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader(tried.vertex), tried.vertex), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader(pixel), pixel));
         state.info.pNext = &RENDERING;
         return state.Create();
      };
      const VkPipeline replaced = create("ReplacedCS", "LibraryPS");
      return {replaced, create("PlainCS", "PlainPS"), replaced};
   }

   void Draw(VkCommandBuffer commands, const Case& tried, std::span<const VkPipeline> pipelines) const
   {
      constexpr VkViewport VIEWPORT = {.width = CALLS * STRIP, .height = STRIP, .maxDepth = 1.f};
      vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
      vkCmdBindIndexBuffer(commands, indices.buffer, 0, VK_INDEX_TYPE_UINT16);
      tried.bind(commands);
      for (uint32_t i = 0; i < CALLS; i++)
      {
         const VkRect2D strip = {{int32_t(i * STRIP), 0}, {STRIP, STRIP}};
         vkCmdSetScissor(commands, 0, 1, &strip);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[i]);
         if (tried.indexed)
            vkCmdDrawIndexed(commands, 3, 1, 0, 0, 0);
         else
            vkCmdDraw(commands, 3, 1, 0, 0);
      }
   }

   void RecordDraws(VkCommandBuffer commands, const Case& tried, std::span<const VkPipeline> pipelines) const
   {
      if (tried.secondary)
      {
         constexpr VkCommandBufferInheritanceRenderingInfo RENDERING = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &TARGET_FORMAT,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
         const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &RENDERING};
         Begin(secondary, &inheritance);
         Draw(secondary, tried, pipelines);
         End(secondary);
      }
      Transition(commands, target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      const VkRenderingAttachmentInfo attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = view,
         .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .flags = tried.secondary ? VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT : 0u,
         .renderArea = {{0, 0}, {CALLS * STRIP, STRIP}},
         .layerCount = 1,
         .colorAttachmentCount = 1,
         .pColorAttachments = &attachment};
      vkCmdBeginRendering(commands, &rendering);
      if (tried.secondary)
         vkCmdExecuteCommands(commands, 1, &secondary);
      else
         Draw(commands, tried, pipelines);
      vkCmdEndRendering(commands);
      Transition(commands, target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      for (uint32_t i = 0; i < CALLS; i++)
      {
         const VkBufferImageCopy copy = {
            .bufferOffset = i * sizeof(uint32_t), .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageOffset = {int32_t(i * STRIP + STRIP / 2), STRIP / 2, 0}, .imageExtent = {1, 1, 1}};
         vkCmdCopyImageToBuffer(commands, target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, results.buffer, 1, &copy);
      }
   }

   void RecordDispatches(VkCommandBuffer commands, const Case& tried, std::span<const VkPipeline> pipelines) const
   {
      constexpr VkMemoryBarrier BARRIER = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      const auto wait = [&] { vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &BARRIER, 0, nullptr, 0, nullptr); };
      tried.bind(commands);
      for (uint32_t i = 0; i < CALLS; i++)
      {
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[i]);
         vkCmdDispatch(commands, 1, 1, 1);
         wait();
         const VkBufferCopy copy = {.srcOffset = OFFSET, .dstOffset = i * sizeof(uint32_t), .size = sizeof(uint32_t)};
         vkCmdCopyBuffer(commands, storage.buffer, results.buffer, 1, &copy);
         wait();
         if (!tried.pass || i > 0)
            continue;
         set_step(TrackingStep::Event);
         vkCmdBindIndexBuffer(commands, indices.buffer, 0, VK_INDEX_TYPE_UINT16);
         set_step(TrackingStep::None);
      }
   }

   void Run(const Case& tried) const
   {
      const std::array<VkPipeline, CALLS> pipelines = CreatePipelines(tried);
      LayoutCounts counts;
      std::array<uint32_t, CALLS> found = {};
      uint32_t passes = 0;
      const uint64_t start = GetTickCount64();
      do // Luma's pipelines may not be made yet
      {
         const uint32_t before = tried.pass ? get_result().dispatches : 0;
         memset(results.data, 0, sizeof(found));
         follow(true, nullptr);
         Begin(frame);
         if (tried.vertex)
            RecordDraws(frame, tried, pipelines);
         else
            RecordDispatches(frame, tried, pipelines);
         constexpr VkMemoryBarrier HOST = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
         vkCmdPipelineBarrier(frame, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &HOST, 0, nullptr, 0, nullptr);
         End(frame);
         follow(false, &counts);
         Submit(queue, frame, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
         WaitAndReset(fence);
         memcpy(found.data(), results.data, sizeof(found));
         passes = tried.pass ? get_result().dispatches - before : 0;
      } while ((found != WANTED || passes != uint32_t(tried.pass)) && GetTickCount64() - start < 5'000);
      Report(found == WANTED && passes == uint32_t(tried.pass), std::string("a replaced shader with Luma's cbuffers, ") + tried.name, std::format("{} {} {}, {} passes", found[0], found[1], found[2], passes));
      // The game binds its set once. Each call has the other layout than the one before.
      const uint32_t binds = !tried.has_set ? 0 : is_amd ? 1 + CALLS
                                                         : 1;
      const bool is_bound = counts.calls == CALLS + passes && (!is_amd || counts.others == 0) && (tried.pass || counts.first_binds == binds);
      Report(is_bound, is_amd ? "  its sets are bound through the layout of each pipeline" : "  its sets aren't bound again",
         std::format("{} calls, {} sets, {} through another layout, set 0 bound {} times", counts.calls, counts.sets, counts.others, counts.first_binds));
   }

   bool is_amd = false; // Or passes for it
   PresentLayerFollowLayouts follow = nullptr;
   void (*set_step)(TrackingStep) = nullptr; // The module's, with "passes"
   TrackingResult (*get_result)() = nullptr;
   VkQueue queue = VK_NULL_HANDLE;
   VkCommandBuffer frame = VK_NULL_HANDLE, secondary = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   Buffer results, storage, uniforms, indices;
   VkImage target = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

// A layout with one set of one buffer, and that set
struct Bound
{
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkDescriptorSet set = VK_NULL_HANDLE;
};

Bound CreateSet(VkDescriptorPool pool, VkDescriptorType type, VkShaderStageFlags stage, const VkDescriptorBufferInfo& buffer, bool destroys_layout = false)
{
   const VkDescriptorSetLayoutBinding binding = {0, type, 1, stage};
   const VkDescriptorSetLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   Check(vkCreateDescriptorSetLayout(device, &info, nullptr, &set_layout), "vkCreateDescriptorSetLayout");
   const Bound bound = {CreatePipelineLayout({&set_layout, 1}), AllocateSet(pool, set_layout)};
   const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = bound.set, .descriptorCount = 1, .descriptorType = type, .pBufferInfo = &buffer};
   vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   if (destroys_layout)
      vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
   else
      cleanup.push_back([set_layout] { vkDestroyDescriptorSetLayout(device, set_layout, nullptr); });
   return bound;
}

void TestCases(const Test& test, bool has_passes)
{
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1}};
   constexpr VkShaderStageFlags VERTEX = VK_SHADER_STAGE_VERTEX_BIT;
   const VkDescriptorPool pool = CreateSetPool(4, SIZES);
   const VkDescriptorBufferInfo placement = {test.uniforms.buffer, OFFSET, 16};
   const Bound fixed = CreateSet(pool, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VERTEX, placement);
   const Bound dynamic = CreateSet(pool, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, VERTEX, {test.uniforms.buffer, 0, 16});
   const Bound orphan = CreateSet(pool, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VERTEX, placement, true);
   const Bound compute = CreateSet(pool, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, VK_SHADER_STAGE_COMPUTE_BIT, {test.storage.buffer, 0, 16});
   constexpr VkDescriptorSetLayoutBinding PUSHED = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VERTEX};
   const VkDescriptorSetLayout pushed_set = CreateSetLayout({&PUSHED, 1}, VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
   const VkPipelineLayout pushed = CreatePipelineLayout({&pushed_set, 1}), constants = CreatePipelineLayout({}, {VERTEX, 0, sizeof(uint64_t)});

   const auto bind = [](const Bound& bound, VkPipelineBindPoint bind_point = VK_PIPELINE_BIND_POINT_GRAPHICS, bool has_offset = false) {
      return [=](VkCommandBuffer commands) {
         constexpr uint32_t DYNAMIC = OFFSET;
         vkCmdBindDescriptorSets(commands, bind_point, bound.layout, 0, 1, &bound.set, has_offset, &DYNAMIC);
      };
   };
   const auto push = [&](VkCommandBuffer commands) {
      const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &placement};
      vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pushed, 0, 1, &write);
   };
   const auto push_constants = [&](VkCommandBuffer commands) {
      constexpr uint64_t SCALE = std::bit_cast<uint32_t>(1.f);
      vkCmdPushConstants(commands, constants, VERTEX, 0, sizeof(SCALE), &SCALE);
   };
   test.Run({.name = "a set", .layout = fixed.layout, .bind = bind(fixed), .vertex = "PlacedVS"});
   test.Run({.name = "a set and indices", .layout = fixed.layout, .bind = bind(fixed), .vertex = "PlacedVS", .indexed = true});
   test.Run({.name = "a dynamic offset", .layout = dynamic.layout, .bind = bind(dynamic, VK_PIPELINE_BIND_POINT_GRAPHICS, true), .vertex = "PlacedVS"});
   test.Run({.name = "a pushed descriptor", .layout = pushed, .bind = push, .vertex = "PlacedVS"});
   test.Run({.name = "push constants", .layout = constants, .bind = push_constants, .vertex = "PushedVS", .has_set = false});
   test.Run({.name = "a set whose layout is destroyed", .layout = orphan.layout, .bind = bind(orphan), .vertex = "PlacedVS"});
   test.Run({.name = "a secondary command buffer", .layout = dynamic.layout, .bind = bind(dynamic, VK_PIPELINE_BIND_POINT_GRAPHICS, true), .vertex = "PlacedVS", .secondary = true});
   const Case dispatches = {.name = "dispatches", .layout = compute.layout, .bind = bind(compute, VK_PIPELINE_BIND_POINT_COMPUTE, true)};
   test.Run(dispatches);
   if (!has_passes)
      return;
   Case after = dispatches;
   after.name = "dispatches around a pass of Luma's";
   after.pass = true;
   test.Run(after);
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll> [passes]", argc);
   const bool has_passes = argc > 3 && strcmp(argv[3], "passes") == 0;
   SetEnvironmentVariableA(has_passes ? "LUMA_TEST_TRACKING" : "LUMA_TEST_REPLACED", "1");
   const HMODULE luma = LoadLibraryA(argv[2]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   const auto is_ready = Get<bool (*)(VkDevice, const char*)>(luma, "LumaVariantsReady");

   CreateInstance("Luma replaced shader test", VK_API_VERSION_1_3, &OnMessage, {"VK_LAYER_LUMA_present", VALIDATION_LAYER});
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan replaced shader test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   constexpr VkPhysicalDeviceVulkan13Features FEATURES13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
   constexpr VkPhysicalDeviceFeatures FEATURES = {.shaderInt64 = VK_TRUE};
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &FEATURES13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(std::size(EXTENSIONS)),
      .ppEnabledExtensionNames = EXTENSIONS,
      .pEnabledFeatures = &FEATURES});
   VK_REPLACED_FUNCTIONS(LOAD_DEVICE)

   const VkCommandPool pool = CreateCommandPool(family);
   Test test = {.is_amd = strcmp(argv[1], "amd") == 0 || GetEnvironmentVariableA("LUMA_LAYER_AMD_DRIVER", nullptr, 0) != 0,
      .follow = Get<PresentLayerFollowLayouts>(GetModuleHandleW(L"PresentLayer.dll"), "FollowLayouts"),
      .queue = GetQueue(family),
      .frame = AllocateCommands(pool),
      .secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY),
      .fence = CreateFence(),
      .results = CreateBuffer(CALLS * sizeof(uint32_t), VK_BUFFER_USAGE_TRANSFER_DST_BIT),
      .storage = CreateBuffer(OFFSET * 2, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT),
      .uniforms = CreateBuffer(OFFSET * 2, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT),
      .indices = CreateBuffer(3 * sizeof(uint16_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT),
      .target = CreateBoundImage(GetImageInfo(CALLS * STRIP, STRIP, TARGET_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT))};
   test.view = CreateView(test.target, TARGET_FORMAT);
   if (has_passes)
   {
      test.set_step = Get<void (*)(TrackingStep)>(luma, "LumaTrackingSet");
      test.get_result = Get<TrackingResult (*)()>(luma, "LumaTrackingGet");
   }
   memset(test.storage.data, 0, OFFSET * 2);
   memset(test.uniforms.data, 0, OFFSET * 2); // Nothing is drawn with what's at 0
   constexpr float SCALE = 1.f;
   memcpy(test.uniforms.data + OFFSET, &SCALE, sizeof(SCALE));
   constexpr uint16_t INDICES[] = {0, 1, 2};
   memcpy(test.indices.data, INDICES, sizeof(INDICES));

   // Luma compiles its shaders while the app presents
   swapchain.Create(160, 90);
   const VkSemaphore acquired = CreateSemaphoreObject();
   for (const uint64_t start = GetTickCount64(); !is_ready(device, "ReplacedCS") || !is_ready(device, "LibraryPS");)
   {
      if (GetTickCount64() - start > 60'000)
         Fail("Luma's shaders aren't compiled", 0);
      PumpMessages();
      const uint32_t image = swapchain.Acquire(acquired);
      Begin(test.frame);
      ClearForPresent(test.frame, swapchain.images[image]);
      End(test.frame);
      Submit(test.queue, test.frame, acquired, swapchain.rendered[image], test.fence);
      Present(test.queue, swapchain.handle, image, swapchain.rendered[image]);
      WaitAndReset(test.fence);
   }
   TestCases(test, has_passes);
   DestroyDevice(swapchain.handle);
   EndApp();
}
