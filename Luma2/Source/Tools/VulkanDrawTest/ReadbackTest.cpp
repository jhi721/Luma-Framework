// The contents of the app's buffers, as a game's mod reads them (Resources::CBufferReadback::Vulkan): what the GPU wrote in video memory, what is bound
// with a dynamic offset, what the CPU has mapped, in and around passes, on queues of other families, and those that can't be read. Copies without a barrier of
// the app's around them are the validation layer's to check.
// Usage: ReadbackTest.exe nvidia|amd <the module's vulkan-1.dll> all|hold|off|now. all: every check. hold: then frames until stdin closes. off: the module
// didn't ask for copies. now: it reads what a call reads as it's recorded (ReadNow), and everything that must end that. Exit code: the failures.

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "PresentLayer.hpp"

namespace {
// clang-format off
#define VK_READBACK_FUNCTIONS(X) \
   X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdUpdateBuffer) X(vkGetDeviceBufferMemoryRequirements) \
   X(vkCmdCopyBuffer) X(vkCmdCopyBuffer2) X(vkCmdCopyImageToBuffer2) X(vkGetBufferDeviceAddress) \
   X(vkResetCommandBuffer) X(vkResetCommandPool) X(vkUnmapMemory)
// clang-format on
VK_READBACK_FUNCTIONS(DECLARE)

constexpr uint32_t FRAMES = 3; // In flight
constexpr VkDeviceSize SLICE = 256; // Of a dynamic offset: every device's alignment fits
constexpr VkDeviceSize OUTPUT_SIZE = 260; // No other buffer's: the layer tells its usage by it
constexpr uint32_t MARK = 0xA5A50000;
constexpr uint32_t TARGET_SIZE = 16;

template <typename Function>
Function Get(HMODULE module, const char* name)
{
   const auto function = reinterpret_cast<Function>(GetProcAddress(module, name));
   if (!function)
      Fail(name, 0);
   return function;
}

struct Queue
{
   VkQueue handle = VK_NULL_HANDLE;
   VkCommandPool pool = VK_NULL_HANDLE;
   uint32_t family = 0;
};

// In video memory
VkBuffer CreateLocalBuffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* chain = nullptr)
{
   const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = chain, .size = size, .usage = usage};
   const VkBuffer buffer = CREATE(Buffer, info);
   VkMemoryRequirements requirements = {};
   vkGetBufferMemoryRequirements(device, buffer, &requirements);
   const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
   cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
   Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
   return buffer;
}

// Everything the app wrote is there for all its next commands
void Synchronize(VkCommandBuffer commands)
{
   const VkMemoryBarrier barrier = {
      .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

// One half of an ownership transfer
void MoveBuffer(VkCommandBuffer commands, VkBuffer buffer, uint32_t from, uint32_t to, bool is_release)
{
   const VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
      .srcAccessMask = is_release ? VK_ACCESS_MEMORY_WRITE_BIT : VkAccessFlags(0),
      .dstAccessMask = is_release ? VkAccessFlags(0) : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .srcQueueFamilyIndex = from,
      .dstQueueFamilyIndex = to,
      .buffer = buffer,
      .size = VK_WHOLE_SIZE};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
}

std::string Hex(uint32_t value)
{
   char text[16];
   snprintf(text, sizeof(text), "0x%08X", value);
   return text;
}

void Expect(const std::string& what, bool found, uint32_t value, uint32_t wanted)
{
   Report(found && value == wanted, what, !found ? "there are no contents" : value != wanted ? Hex(value) + " instead of " + Hex(wanted)
                                                                                             : "");
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll> all|hold|off|now", argc);
   const std::string mode = argv[3];
   SetEnvironmentVariableA("LUMA_TEST_READBACK", mode == "off" ? "off" : mode == "now" ? "now"
                                                                                       : "on");
   const HMODULE luma = LoadLibraryA(argv[2]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   const auto read_mapped = Get<bool (*)(VkDevice, VkBuffer, VkDeviceSize, uint32_t*)>(luma, "LumaReadbackMapped");
   const auto read_buffer = Get<bool (*)(VkCommandBuffer, VkBuffer, VkDeviceSize, void*, size_t)>(luma, "LumaReadbackBuffer");
   const auto read_bound = Get<bool (*)(VkCommandBuffer, uint32_t, uint32_t, VkDeviceSize, void*, size_t)>(luma, "LumaReadbackBound");
   const auto read_now = Get<bool (*)(VkCommandBuffer, uint32_t, uint32_t, VkDeviceSize, void*, size_t)>(luma, "LumaReadbackNow");
   const auto read_pushed_now = Get<bool (*)(VkCommandBuffer, uint32_t, VkDeviceSize, void*, size_t)>(luma, "LumaReadbackPushedNow");
   const auto get_uploads = Get<bool (*)(VkDevice, size_t*, size_t*, uint64_t*)>(luma, "LumaReadbackUploads");
   const auto record_copy = Get<int (*)(VkCommandBuffer, VkBuffer, VkDeviceSize, VkDeviceSize)>(luma, "LumaReadbackRecord");
   const auto try_copy = Get<bool (*)(int, void*, size_t)>(luma, "LumaReadbackTry");
   WatchStdin();

   // ---- The device, with what the card has of what the checks can do without ----

   CreateInstance("Luma readback test", VK_API_VERSION_1_3, &OnMessage, {"VK_LAYER_LUMA_present", VALIDATION_LAYER});
   const auto get_usage = Get<PresentLayerGetBufferUsage>(GetModuleHandleW(L"PresentLayer.dll"), "GetBufferUsage");
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   std::vector<VkDeviceQueueCreateInfo> queue_infos = {GetQueueInfo(family)};
   // One with compute alone and one with copies alone
   for (const uint32_t other : {FindComputeFamily(), FindFamily(VK_QUEUE_TRANSFER_BIT, VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)})
   {
      if (other != UINT32_MAX)
         queue_infos.push_back(GetQueueInfo(other));
   }
   VkPhysicalDeviceFeatures supported = {};
   vkGetPhysicalDeviceFeatures(physical_device, &supported);
   const VkPhysicalDeviceFeatures features = {.sparseBinding = supported.sparseBinding};
   VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, .maintenance5 = VK_TRUE};
   std::vector<const char*> extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   const bool has_usage2 = HasExtension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
   if (has_usage2)
      extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
   VkPhysicalDeviceVulkan12Features features12 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = has_usage2 ? &maintenance5 : nullptr, .bufferDeviceAddress = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
      .pNext = &features12,
      .dynamicRendering = VK_TRUE,
      .maintenance4 = VK_TRUE};
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan readback test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = uint32_t(queue_infos.size()),
      .pQueueCreateInfos = queue_infos.data(),
      .enabledExtensionCount = uint32_t(extensions.size()),
      .ppEnabledExtensionNames = extensions.data(),
      .pEnabledFeatures = &features});
   VK_READBACK_FUNCTIONS(LOAD_DEVICE)
   std::vector<Queue> queues;
   for (const VkDeviceQueueCreateInfo& info : queue_infos)
      queues.push_back({GetQueue(info.queueFamilyIndex), CreateCommandPool(info.queueFamilyIndex), info.queueFamilyIndex});
   const Queue& graphics = queues.front();
   swapchain.Create(160, 90);

   // ---- The app's frame: it updates constants in video memory and dispatches with them ----

   constexpr VkBufferUsageFlags UNIFORM = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, STORAGE = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, WRITTEN = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
   const VkBuffer constants = CreateLocalBuffer(FRAMES * SLICE, UNIFORM | WRITTEN);
   const VkBuffer output = CreateLocalBuffer(OUTPUT_SIZE, STORAGE);
   const Buffer mapped = CreateBuffer(FRAMES * SLICE, UNIFORM);
   const VkDescriptorSetLayoutBinding bindings[] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
      {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(bindings);
   const VkDescriptorPoolSize pool_sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
   const VkDescriptorSet set = AllocateSet(CreateSetPool(1, pool_sizes), set_layout);
   const VkDescriptorBufferInfo bound[] = {{constants, 0, 16}, {output, 0, VK_WHOLE_SIZE}, {mapped.buffer, 0, 16}};
   std::vector<VkWriteDescriptorSet> writes;
   for (uint32_t i = 0; i < 3; i++)
      writes.push_back({.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i, .descriptorCount = 1, .descriptorType = bindings[i].descriptorType, .pBufferInfo = &bound[i]});
   vkUpdateDescriptorSets(device, uint32_t(writes.size()), writes.data(), 0, nullptr);
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1});
   const VkPipeline pipeline = CreateComputePipeline(layout, LoadShader("ReadbackCS"), "ReadbackCS");

   struct Frame
   {
      VkCommandBuffer commands = VK_NULL_HANDLE;
      VkFence fence = VK_NULL_HANDLE;
      VkSemaphore acquired = VK_NULL_HANDLE;
   };

   std::vector<Frame> frames;
   for (uint32_t i = 0; i < FRAMES; i++)
      frames.push_back({AllocateCommands(graphics.pool), CreateFence(VK_FENCE_CREATE_SIGNALED_BIT), CreateSemaphoreObject()});
   uint32_t frame = 0;
   const auto get_mapped = [](uint32_t index) { return (index * 7) & 0xFF; };
   const auto run_frame = [&](const std::function<void(VkCommandBuffer)>& after) {
      PumpMessages();
      const Frame& current = frames[frame % FRAMES];
      const uint32_t offset = uint32_t(frame % FRAMES * SLICE);
      WaitAndReset(current.fence);
      const uint32_t image = swapchain.Acquire(current.acquired);
      const uint32_t mapped_values[4] = {MARK, get_mapped(frame), frame, 0};
      memcpy(mapped.data + offset, mapped_values, sizeof(mapped_values));
      Begin(current.commands);
      const uint32_t values[4] = {frame, frame % FRAMES, MARK + frame, ~frame};
      Synchronize(current.commands);
      vkCmdUpdateBuffer(current.commands, constants, offset, sizeof(values), values);
      Synchronize(current.commands);
      vkCmdBindPipeline(current.commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      const uint32_t offsets[] = {offset, offset};
      vkCmdBindDescriptorSets(current.commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 2, offsets);
      vkCmdDispatch(current.commands, 1, 1, 1);
      after(current.commands);
      ClearForPresent(current.commands, swapchain.images[image]);
      End(current.commands);
      Submit(graphics.handle, current.commands, current.acquired, swapchain.rendered[image], current.fence);
      Present(graphics.handle, swapchain.handle, image, swapchain.rendered[image]);
      frame++;
   };
   const auto nothing = [](VkCommandBuffer) {};
   const auto get_output = [&](uint32_t index, uint32_t word) { return (index << 16) + (get_mapped(index) << 8) + word; };

   if (mode == "now")
   {
      // Command buffers that are never submitted, but for the few that say so: what is wrong in them never reaches the GPU
      constexpr VkBufferUsageFlags SOURCE = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, ADDRESS = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      static constexpr VkDeviceSize SIZE = 256;
      constexpr uint32_t DRAWS = 2000;
      const Buffer staging = CreateBuffer(DRAWS * SIZE, SOURCE);
      const auto stage = [&](uint32_t slot, uint32_t value) {
         uint32_t words[SIZE / 4];
         for (uint32_t i = 0; i < SIZE / 4; i++)
            words[i] = value + i;
         memcpy(staging.data + slot * SIZE, words, sizeof(words));
      };
      const VkBuffer local = CreateLocalBuffer(DRAWS * SIZE, UNIFORM | STORAGE | WRITTEN);
      const VkPushConstantRange pushes = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 16};
      const VkPipelineLayout pushing_layout = CreatePipelineLayout({&set_layout, 1}, pushes);
      constexpr uint32_t SETS = 16;
      const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 2 * SETS}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SETS}};
      const VkDescriptorPool pool = CreateSetPool(SETS, sizes);
      const auto make_set = [&](VkBuffer uniform, VkBuffer storage) {
         const VkDescriptorSet made = AllocateSet(pool, set_layout);
         const VkDescriptorBufferInfo buffers[] = {{uniform, 0, SIZE}, {storage, 0, SIZE}, {mapped.buffer, 0, 16}};
         for (uint32_t i = 0; i < 3; i++)
         {
            writes[i].dstSet = made;
            writes[i].pBufferInfo = &buffers[i];
         }
         vkUpdateDescriptorSets(device, 3, writes.data(), 0, nullptr);
         return made;
      };
      const VkDescriptorSet local_set = make_set(local, output), writing_set = make_set(constants, local);
      const auto bind = [&](VkCommandBuffer commands, VkDescriptorSet with, uint32_t slot = 0) {
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
         const uint32_t offsets[] = {uint32_t(slot * SIZE), 0};
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &with, 2, offsets);
      };
      const auto copy = [&](VkCommandBuffer commands, VkBuffer target, uint32_t from, uint32_t to = 0, VkDeviceSize size = SIZE, VkDeviceSize offset = 0) {
         const VkBufferCopy region = {from * SIZE, to * SIZE + offset, size};
         Synchronize(commands);
         vkCmdCopyBuffer(commands, staging.buffer, target, 1, &region);
         Synchronize(commands);
      };
      const auto begin = [&](VkCommandPool from) {
         const VkCommandBuffer made = AllocateCommands(from);
         Begin(made);
         return made;
      };
      // The word at `offset` of what is bound, 0 for none: no staged value is
      const auto now = [&](VkCommandBuffer commands, VkDeviceSize offset = 0, uint32_t count = 1) {
         uint32_t words[SIZE / 4] = {};
         return read_now(commands, 0, 0, offset, words, count * 4) ? words[0] : 0;
      };
      const auto is = [&](const std::string& what, uint32_t found, uint32_t wanted) { Report(found == wanted, what, found == 0 ? "nothing" : Hex(found)); };
      stage(0, 0x1000);
      stage(1, 0x2000);

      // Each of them on a command buffer of its own, after a copy that can be read
      const auto after = [&](const std::string& what, uint32_t wanted, const std::function<void(VkCommandBuffer)>& commands) {
         const VkCommandBuffer made = begin(graphics.pool);
         copy(made, local, 0);
         bind(made, local_set);
         const uint32_t before = now(made);
         commands(made);
         is(what, before == 0x1000 ? now(made) : 0xBAD, wanted);
         vkFreeCommandBuffers(device, graphics.pool, 1, &made);
      };
      after("what a copy uploads", 0x1000, [](VkCommandBuffer) {});
      after("what the next one does", 0x2000, [&](VkCommandBuffer commands) { copy(commands, local, 1); });
      after("by vkCmdCopyBuffer2", 0x2000, [&](VkCommandBuffer commands) {
         const VkBufferCopy2 region = {.sType = VK_STRUCTURE_TYPE_BUFFER_COPY_2, .srcOffset = SIZE, .size = SIZE};
         const VkCopyBufferInfo2 info = {.sType = VK_STRUCTURE_TYPE_COPY_BUFFER_INFO_2, .srcBuffer = staging.buffer, .dstBuffer = local, .regionCount = 1, .pRegions = &region};
         vkCmdCopyBuffer2(commands, &info);
      });
      after("vkCmdUpdateBuffer ends it", 0, [&](VkCommandBuffer commands) {
         const uint32_t word = 1;
         vkCmdUpdateBuffer(commands, local, 0, 4, &word);
      });
      after("vkCmdFillBuffer ends it", 0, [&](VkCommandBuffer commands) { vkCmdFillBuffer(commands, local, 0, VK_WHOLE_SIZE, 1); });
      const VkImage source = CreateBoundImage(GetImageInfo(4, 4, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_SRC_BIT));
      const VkBufferImageCopy rows = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {4, 4, 1}};
      after("vkCmdCopyImageToBuffer ends it", 0, [&](VkCommandBuffer commands) { vkCmdCopyImageToBuffer(commands, source, VK_IMAGE_LAYOUT_GENERAL, local, 1, &rows); });
      after("vkCmdCopyImageToBuffer2 ends it", 0, [&](VkCommandBuffer commands) {
         const VkBufferImageCopy2 region = {.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2, .imageSubresource = rows.imageSubresource, .imageExtent = rows.imageExtent};
         const VkCopyImageToBufferInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2, .srcImage = source, .srcImageLayout = VK_IMAGE_LAYOUT_GENERAL, .dstBuffer = local, .regionCount = 1, .pRegions = &region};
         vkCmdCopyImageToBuffer2(commands, &info);
      });
      after("a dispatch that can write to it ends it", 0, [&](VkCommandBuffer commands) {
         bind(commands, writing_set);
         vkCmdDispatch(commands, 1, 1, 1);
         bind(commands, local_set);
      });
      after("one that can't doesn't", 0x1000, [&](VkCommandBuffer commands) { vkCmdDispatch(commands, 1, 1, 1); });
      after("a copy over a part of it: nothing across its edge", 0, [&](VkCommandBuffer commands) {
         copy(commands, local, 1, 0, 8, 64);
         is("the part before it", now(commands, 60), 0x1000 + 15);
         is("the part itself", now(commands, 64, 2), 0x2000);
         is("the part after it", now(commands, 72, 46), 0x1000 + 18);
         is("across its first edge", now(commands, 60, 2), 0);
         is("across its last edge", now(commands, 68, 2), 0);
         vkCmdFillBuffer(commands, local, 0, 4, 1);
      });

      // On a second command buffer, which was recorded at the same time
      const auto across = [&](const std::string& what, uint32_t wanted, const std::function<void(VkCommandPool, VkCommandBuffer)>& end) {
         const VkCommandPool own_pool = CreateCommandPool(graphics.family);
         const VkCommandBuffer first = begin(own_pool), second = begin(graphics.pool);
         copy(first, local, 0);
         bind(second, local_set);
         const uint32_t before = now(second);
         end(own_pool, first);
         is(what, before == 0x1000 ? now(second) : 0xBAD, wanted);
         vkFreeCommandBuffers(device, graphics.pool, 1, &second);
      };
      across("a copy on another command buffer", 0x1000, [](VkCommandPool, VkCommandBuffer) {});
      across("vkResetCommandBuffer ends it", 0, [](VkCommandPool, VkCommandBuffer commands) { Check(vkResetCommandBuffer(commands, 0), "vkResetCommandBuffer"); });
      across("vkResetCommandPool ends it", 0, [](VkCommandPool from, VkCommandBuffer) { Check(vkResetCommandPool(device, from, 0), "vkResetCommandPool"); });
      across("the next vkBeginCommandBuffer ends it", 0, [](VkCommandPool, VkCommandBuffer commands) {
         End(commands);
         Begin(commands);
      });
      across("vkFreeCommandBuffers ends it", 0, [](VkCommandPool from, VkCommandBuffer commands) { vkFreeCommandBuffers(device, from, 1, &commands); });
      const auto submit_copy = [&](VkCommandBuffer commands) {
         End(commands);
         const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
         Check(vkQueueSubmit(graphics.handle, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit");
         Check(vkQueueWaitIdle(graphics.handle), "vkQueueWaitIdle");
      };
      across("once it's submitted, what it was then", 0x1000, [&](VkCommandPool, VkCommandBuffer commands) {
         submit_copy(commands);
         stage(0, 0x6000);
      });
      stage(0, 0x1000);
      across("the same after a reset", 0x1000, [&](VkCommandPool from, VkCommandBuffer commands) {
         submit_copy(commands);
         Check(vkResetCommandPool(device, from, 0), "vkResetCommandPool");
      });
      across("a write after it ends that", 0, [&](VkCommandPool, VkCommandBuffer commands) {
         submit_copy(commands);
         const VkCommandBuffer later = begin(graphics.pool);
         vkCmdFillBuffer(later, local, 0, VK_WHOLE_SIZE, 1);
         vkFreeCommandBuffers(device, graphics.pool, 1, &later);
      });
      across("one over a part of it leaves the rest", 0x1000, [&](VkCommandPool, VkCommandBuffer commands) {
         submit_copy(commands);
         const VkCommandBuffer later = begin(graphics.pool);
         vkCmdFillBuffer(later, local, 64, 8, 1);
         bind(later, local_set);
         is("what is before it", now(later, 60), 0x1000 + 15);
         is("what is after it", now(later, 72, 46), 0x1000 + 18);
         is("across its edge", now(later, 60, 2), 0);
         vkFreeCommandBuffers(device, graphics.pool, 1, &later);
      });
      across("only its last copies are kept", 0, [&](VkCommandPool, VkCommandBuffer commands) {
         for (uint32_t i = 1; i <= 8; i++)
            copy(commands, local, 1, i);
         submit_copy(commands);
      });
      {
         const VkCommandPool own_pool = CreateCommandPool(graphics.family);
         const VkCommandBuffer first = begin(own_pool), second = begin(graphics.pool);
         std::thread([&] { copy(first, local, 0); }).join();
         bind(second, local_set);
         is("a copy recorded by another thread isn't certain", now(second), 0);
         const VkCommandBuffer secondary = AllocateCommands(own_pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
         const VkCommandBufferInheritanceInfo in_none = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
         Begin(secondary, &in_none, false);
         copy(secondary, local, 0);
         End(secondary);
         vkCmdExecuteCommands(second, 1, &secondary);
         bind(second, local_set);
         is("nor is one on a secondary command buffer that is executed", now(second), 0);
      }

      // ---- The objects ----

      struct Raw
      {
         VkBuffer buffer = VK_NULL_HANDLE;
         VkDeviceMemory memory = VK_NULL_HANDLE;
      };

      std::vector<VkBuffer> made_buffers;
      std::vector<VkDeviceMemory> made_memory;
      const auto destroy_buffer = [&](VkBuffer buffer) {
         std::erase(made_buffers, buffer);
         vkDestroyBuffer(device, buffer, nullptr);
      };
      const auto free_memory = [&](VkDeviceMemory memory) {
         std::erase(made_memory, memory);
         vkFreeMemory(device, memory, nullptr);
      };
      const auto make_buffer = [&](VkBufferUsageFlags usage, VkDeviceMemory over = VK_NULL_HANDLE, VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
         const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = SIZE, .usage = usage};
         Raw made = {.memory = over};
         Check(vkCreateBuffer(device, &info, nullptr, &made.buffer), "vkCreateBuffer");
         VkMemoryRequirements requirements = {};
         vkGetBufferMemoryRequirements(device, made.buffer, &requirements);
         constexpr VkMemoryAllocateFlagsInfo WITH_ADDRESS = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
         made_buffers.push_back(made.buffer);
         if (over == VK_NULL_HANDLE)
            made_memory.push_back(made.memory = Allocate(requirements, flags, usage & ADDRESS ? &WITH_ADDRESS : nullptr));
         Check(vkBindBufferMemory(device, made.buffer, made.memory, 0), "vkBindBufferMemory");
         return made;
      };
      const auto map = [&](const Raw& raw) {
         void* data = nullptr;
         Check(vkMapMemory(device, raw.memory, 0, VK_WHOLE_SIZE, 0, &data), "vkMapMemory");
         return static_cast<uint32_t*>(data);
      };
      constexpr VkMemoryPropertyFlags SEEN = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      const auto from_source = [&](const std::string& what, const std::function<void(const Raw&, uint32_t*)>& end) {
         const Raw raw = make_buffer(SOURCE, VK_NULL_HANDLE, SEEN);
         uint32_t* const data = map(raw);
         data[0] = 0x3000;
         const VkCommandBuffer commands = begin(graphics.pool);
         const VkBufferCopy region = {0, 0, SIZE};
         vkCmdCopyBuffer(commands, raw.buffer, local, 1, &region);
         bind(commands, local_set);
         const uint32_t before = now(commands);
         end(raw, data);
         is(what, before == 0x3000 ? now(commands) : 0xBAD, 0);
         vkFreeCommandBuffers(device, graphics.pool, 1, &commands);
      };
      from_source("a destroyed source ends it", [&](const Raw& raw, uint32_t*) { destroy_buffer(raw.buffer); });
      from_source("a source whose memory is freed ends it", [&](const Raw& raw, uint32_t*) { free_memory(raw.memory); });
      from_source("one that is unmapped ends it", [](const Raw& raw, uint32_t*) { vkUnmapMemory(device, raw.memory); });
      from_source("and stays so when it's mapped again", [&](const Raw& raw, uint32_t*) {
         vkUnmapMemory(device, raw.memory);
         map(raw)[0] = 0x4000;
      });
      {
         const Raw first = make_buffer(UNIFORM | WRITTEN), alias = make_buffer(UNIFORM | WRITTEN, first.memory);
         const VkDescriptorSet alias_set = make_set(alias.buffer, output);
         const VkCommandBuffer commands = begin(graphics.pool);
         copy(commands, first.buffer, 0);
         bind(commands, alias_set);
         is("a copy to another buffer over the same memory", now(commands), 0x1000);
         destroy_buffer(first.buffer);
         is("a destroyed target ends it", now(commands), 0);
      }

      // ---- Mapped itself: nothing is copied ----

      const Raw direct = make_buffer(UNIFORM | WRITTEN | ADDRESS, VK_NULL_HANDLE, SEEN);
      uint32_t* const direct_data = map(direct);
      const VkDescriptorSet direct_set = make_set(direct.buffer, output);
      const auto read_direct = [&] {
         const VkCommandBuffer commands = begin(graphics.pool);
         bind(commands, direct_set);
         const uint32_t found = now(commands);
         vkFreeCommandBuffers(device, graphics.pool, 1, &commands);
         return found;
      };
      direct_data[0] = 0x5000;
      is("a bound buffer the CPU has mapped", read_direct(), 0x5000);
      direct_data[0] = 0x5001;
      is("what the CPU wrote since", read_direct(), 0x5001);
      const auto submit_fill = [&](VkCommandBuffer commands) {
         const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
         Check(vkQueueSubmit(graphics.handle, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit");
         Check(vkQueueWaitIdle(graphics.handle), "vkQueueWaitIdle");
      };
      const auto wait_frames = [&] {
         for (int i = 0; i < 10; i++)
            run_frame(nothing);
      };
      {
         const VkCommandBuffer commands = begin(graphics.pool);
         vkCmdFillBuffer(commands, direct.buffer, 0, VK_WHOLE_SIZE, 0x5002);
         is("a command that writes to it ends that", read_direct(), 0);
         End(commands);
         submit_fill(commands);
         is("also when it's submitted, it may not have run", read_direct(), 0);
         wait_frames();
         is("but not for good", read_direct(), 0x5002);
      }
      {
         const VkCommandBuffer commands = AllocateCommands(graphics.pool);
         const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
         Check(vkBeginCommandBuffer(commands, &info), "vkBeginCommandBuffer");
         vkCmdFillBuffer(commands, direct.buffer, 0, VK_WHOLE_SIZE, 0x5003);
         End(commands);
         submit_fill(commands);
         wait_frames();
         is("once a recording ran", read_direct(), 0x5003);
         submit_fill(commands);
         is("the same one submitted again ends it", read_direct(), 0);
         wait_frames();
         is("and not for good either", read_direct(), 0x5003);
      }

      // By an address in the push constants, as DXVK 3 has D3D9's constants on AMD
      {
         const Raw addressed = make_buffer(UNIFORM | WRITTEN | ADDRESS);
         const VkBufferDeviceAddressInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = addressed.buffer};
         const VkBufferDeviceAddressInfo direct_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = direct.buffer};
         const VkDeviceAddress values[] = {vkGetBufferDeviceAddress(device, &info) + 16, vkGetBufferDeviceAddress(device, &direct_info)};
         const VkCommandBuffer commands = begin(graphics.pool);
         copy(commands, addressed.buffer, 0);
         vkCmdPushConstants(commands, pushing_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(values), values);
         uint32_t value = 0;
         bool found = read_pushed_now(commands, 0, 8, &value, 4);
         Expect("a buffer by its address", found, value, 0x1000 + 6);
         found = read_pushed_now(commands, 8, 0, &value, 4);
         Expect("a mapped one by its address", found, value, 0x5003);
         Report(!read_pushed_now(commands, 0, SIZE - 16, &value, 4), "nothing past the end of it");
         vkCmdFillBuffer(commands, addressed.buffer, 0, VK_WHOLE_SIZE, 1);
         Report(!read_pushed_now(commands, 0, 8, &value, 4), "a fill ends it there too");
      }

      // ---- As a frame has them: each draw its own ----

      size_t followed = 0, most = 0;
      uint64_t overflows = 0;
      {
         LARGE_INTEGER frequency = {}, start = {}, middle = {}, end = {};
         QueryPerformanceFrequency(&frequency);
         uint32_t wrong = 0;
         double copies_ms = 0., reads_ms = 0.;
         constexpr uint32_t ROUNDS = 20;
         for (uint32_t round = 0; round < ROUNDS; round++)
         {
            for (uint32_t i = 0; i < DRAWS; i++)
               stage(i, (round * DRAWS + i + 1) << 8);
            const VkCommandBuffer commands = begin(graphics.pool);
            QueryPerformanceCounter(&start);
            for (uint32_t i = 0; i < DRAWS; i++)
               copy(commands, local, i, i);
            QueryPerformanceCounter(&middle);
            copies_ms += double(middle.QuadPart - start.QuadPart) * 1000. / double(frequency.QuadPart);
            for (uint32_t i = 0; i < DRAWS; i++)
            {
               bind(commands, local_set, i);
               uint32_t words[32] = {};
               QueryPerformanceCounter(&start);
               const bool found = read_now(commands, 0, 0, 0, words, 64) && read_now(commands, 0, 0, 64, words + 16, 64);
               QueryPerformanceCounter(&end);
               reads_ms += double(end.QuadPart - start.QuadPart) * 1000. / double(frequency.QuadPart);
               wrong += !found || words[0] != (round * DRAWS + i + 1) << 8 || words[31] != words[0] + 31;
            }
            vkFreeCommandBuffers(device, graphics.pool, 1, &commands);
         }
         Report(wrong == 0, "2000 draws' own constants", std::to_string(wrong) + " wrong");
         const bool counted = get_uploads(device, &followed, &most, &overflows);
         Report(counted && most <= 3 * DRAWS && overflows == 0, "its writes are few", std::to_string(followed) + " now, " + std::to_string(most) + " at most");
         printf("  time of %u copies: %.3f ms, of their reads (two matrices each): %.3f ms\n", DRAWS, copies_ms / ROUNDS, reads_ms / ROUNDS);
      }
      {
         const VkCommandBuffer commands = begin(graphics.pool);
         bind(commands, local_set);
         // Each to a place of its own, without the barriers of `copy`
         const auto copy_words = [&](VkBuffer target, uint32_t copies) {
            for (uint32_t i = 0; i < copies; i++)
            {
               const VkBufferCopy region = {0, i * 8, 4};
               vkCmdCopyBuffer(commands, staging.buffer, target, 1, &region);
            }
         };
         copy_words(local, DRAWS * SIZE / 8);
         is("before the limit", now(commands), ((20 - 1) * DRAWS + 1) << 8);
         constexpr uint32_t LARGE = 60'000;
         const Buffer large = CreateBuffer(LARGE * 8, WRITTEN);
         copy_words(large.buffer, LARGE);
         is("past the limit nothing is certain", now(commands), 0);
         is("nor what is mapped", read_direct(), 0);
         get_uploads(device, &followed, &most, &overflows);
         Report(overflows == 1 && most <= 65'536, "the limit holds", std::to_string(most) + " at most, " + std::to_string(overflows) + " times");
         wait_frames();
         copy(commands, local, 0);
         Report(now(commands) != 0 && read_direct() == 0x5003, "some frames later they are read again");
      }
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      while (!made_buffers.empty())
         destroy_buffer(made_buffers.back());
      while (!made_memory.empty())
         free_memory(made_memory.back());
      DestroyDevice(swapchain.handle);
      EndApp();
   }

   if (mode == "off")
   {
      size_t followed = 0;
      uint64_t overflows = 0;
      Report(!get_uploads(device, &followed, &followed, &overflows), "nothing follows the copies without the module's option");
      uint32_t value = 0;
      bool found = false, mapped_found = false;
      for (int i = 0; i < 6; i++)
         run_frame([&](VkCommandBuffer commands) {
            found |= read_buffer(commands, output, 0, &value, sizeof(value));
            found |= record_copy(commands, output, 0, 4) >= 0;
            mapped_found |= read_buffer(commands, mapped.buffer, frame % FRAMES * SLICE, &value, sizeof(value)) && value == MARK;
         });
      Report(!found, "a buffer in video memory without the module's option");
      Report(mapped_found, "a mapped one without it");
      VkBufferUsageFlags created = 0, asked = 0;
      get_usage(OUTPUT_SIZE, &created, &asked);
      printf("  the usage of a buffer the app made with 0x%X: 0x%X\n", STORAGE, created);
      DestroyDevice(swapchain.handle);
      EndApp();
   }

   // ---- Every frame, with several in flight ----

   {
      uint32_t first_frame = 0, last_frame = 0, wrong = 0, older = 0, reads = 0, latest = 0;
      uint32_t bound_reads = 0, bound_wrong = 0, bound_latest = 0, mapped_wrong = 0;
      constexpr uint32_t COUNT = 24;
      for (uint32_t i = 0; i < COUNT; i++)
         run_frame([&](VkCommandBuffer commands) {
            // From the middle of what the shader wrote: words 5 to 8
            uint32_t words[4] = {};
            if (read_buffer(commands, output, 20, words, sizeof(words)))
            {
               const uint32_t read = words[0] >> 16;
               for (uint32_t word = 0; word < 4; word++)
                  wrong += words[word] != get_output(read, 5 + word);
               first_frame = reads++ == 0 ? frame : first_frame;
               older += read < last_frame;
               last_frame = read;
               latest = frame - read;
            }
            // The third word at the dynamic offset, which is another one every frame
            uint32_t values[2] = {};
            if (read_bound(commands, 0, 0, 8, values, sizeof(values)))
            {
               bound_reads++;
               bound_latest = frame - (values[0] - MARK);
               bound_wrong += values[0] < MARK || values[0] >= MARK + frame || values[1] != ~(values[0] - MARK);
            }
            // What is mapped is this frame's already
            uint32_t now[2] = {};
            mapped_wrong += !read_bound(commands, 0, 2, 4, now, sizeof(now)) || now[0] != get_mapped(frame) || now[1] != frame;
            uint32_t one = 0;
            mapped_wrong += !read_buffer(commands, mapped.buffer, frame % FRAMES * SLICE + 8, &one, sizeof(one)) || one != frame;
            mapped_wrong += !read_mapped(device, mapped.buffer, frame % FRAMES * SLICE + 4, &one) || one != get_mapped(frame);
         });
      const std::string late = std::to_string(latest) + " frames old";
      Report(reads >= COUNT - FRAMES - 2 && first_frame > 0, "a buffer a compute shader wrote is read, some frames later", std::to_string(reads) + " reads from frame " + std::to_string(first_frame));
      Report(wrong == 0 && older == 0, "its contents at an offset", std::to_string(wrong) + " wrong, " + std::to_string(older) + " out of order");
      Report(latest >= 1 && latest <= FRAMES + 1, "the last copy that is done", late);
      Report(bound_reads >= COUNT - FRAMES - 2 && bound_wrong == 0 && bound_latest <= FRAMES + 1, "constants in video memory at a dynamic offset",
         std::to_string(bound_reads) + " reads, " + std::to_string(bound_wrong) + " wrong, " + std::to_string(bound_latest) + " frames old");
      Report(mapped_wrong == 0, "mapped ones at once", std::to_string(mapped_wrong) + " wrong");
   }

   // ---- Single copies ----

   const VkFence fence = CreateFence();
   const auto record = [](const Queue& queue, const std::function<void(VkCommandBuffer)>& commands) {
      const VkCommandBuffer made = AllocateCommands(queue.pool);
      Begin(made);
      commands(made);
      End(made);
      return made;
   };
   const auto submit = [&](const Queue& queue, std::initializer_list<VkCommandBuffer> commands) {
      const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = uint32_t(commands.size()), .pCommandBuffers = commands.begin()};
      Check(vkQueueSubmit(queue.handle, 1, &info, fence), "vkQueueSubmit");
      WaitAndReset(fence);
      Check(vkQueueWaitIdle(queue.handle), "vkQueueWaitIdle"); // For Luma's submission after it
   };
   const auto run = [&](const Queue& queue, const std::function<void(VkCommandBuffer)>& commands) { submit(queue, {record(queue, commands)}); };
   const auto expect_copy = [&](const std::string& what, int copy, uint32_t wanted) {
      uint32_t value = 0;
      const bool found = try_copy(copy, &value, sizeof(value));
      Expect(what, found, value, wanted);
   };
   const auto fill = [](VkCommandBuffer commands, VkBuffer buffer, uint32_t value) { vkCmdFillBuffer(commands, buffer, 0, VK_WHOLE_SIZE, value); };
   const VkBuffer target = CreateLocalBuffer(1024, WRITTEN);
   int copy = -1;
   // No barrier of the app's on either side of the copy
   run(graphics, [&](VkCommandBuffer commands) {
      Synchronize(commands);
      fill(commands, target, 0x101);
      copy = record_copy(commands, target, 16, 512);
      uint32_t value = 0;
      Report(!try_copy(copy, &value, sizeof(value)), "a copy isn't there before the GPU made it");
      fill(commands, target, 0x102);
   });
   expect_copy("a copy between two writes", copy, 0x101);

   const VkImage image = CreateBoundImage(GetImageInfo(TARGET_SIZE, TARGET_SIZE, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT));
   const VkImageView view = CreateView(image, VK_FORMAT_R8G8B8A8_UNORM);
   const VkRenderingAttachmentInfo attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = view,
      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   const auto get_rendering = [&](VkRenderingFlags flags) {
      return VkRenderingInfo{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .flags = flags,
         .renderArea = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}},
         .layerCount = 1,
         .colorAttachmentCount = 1,
         .pColorAttachments = &attachment};
   };
   const auto start_pass = [&](VkCommandBuffer commands, uint32_t value) {
      Transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      fill(commands, target, value);
   };
   run(graphics, [&](VkCommandBuffer commands) {
      start_pass(commands, 0x201);
      const VkRenderingInfo rendering = get_rendering(0);
      vkCmdBeginRendering(commands, &rendering);
      copy = record_copy(commands, target, 0, 4);
      vkCmdEndRendering(commands);
   });
   expect_copy("a copy in dynamic rendering", copy, 0x201);

   const VkAttachmentDescription description = {.format = VK_FORMAT_R8G8B8A8_UNORM,
      .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color};
   const VkRenderPassCreateInfo pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &description, .subpassCount = 1, .pSubpasses = &subpass};
   const VkRenderPass pass = CREATE(RenderPass, pass_info);
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, TARGET_SIZE, TARGET_SIZE, {&view, 1});
   const VkClearValue clear = {};
   const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = pass,
      .framebuffer = framebuffer,
      .renderArea = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}},
      .clearValueCount = 1,
      .pClearValues = &clear};
   run(graphics, [&](VkCommandBuffer commands) {
      start_pass(commands, 0x301);
      vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
      copy = record_copy(commands, target, 0, 4);
      vkCmdEndRenderPass(commands);
   });
   expect_copy("a copy in a render pass", copy, 0x301);

   // In a secondary command buffer that is in the primary one's pass, and in one that isn't
   const VkCommandBufferInheritanceInfo in_pass = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = pass, .framebuffer = framebuffer};
   const VkCommandBufferInheritanceInfo in_none = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
   const VkCommandBuffer secondary = AllocateCommands(graphics.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY), other_secondary = AllocateCommands(graphics.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   Begin(secondary, &in_pass);
   copy = record_copy(secondary, target, 0, 4);
   End(secondary);
   Begin(other_secondary, &in_none, false);
   const int other_copy = record_copy(other_secondary, target, 4, 4);
   End(other_secondary);
   run(graphics, [&](VkCommandBuffer commands) {
      start_pass(commands, 0x401);
      vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
      vkCmdExecuteCommands(commands, 1, &secondary);
      vkCmdEndRenderPass(commands);
      fill(commands, target, 0x402);
      vkCmdExecuteCommands(commands, 1, &other_secondary);
   });
   expect_copy("a copy in a secondary command buffer of a render pass", copy, 0x401);
   expect_copy("a copy in one outside of it", other_copy, 0x402);

   // A pass that goes on in the next command buffer: nothing can be recorded between the two
   int resumed_copy = -1;
   const VkCommandBuffer suspends = record(graphics, [&](VkCommandBuffer commands) {
      start_pass(commands, 0x501);
      const VkRenderingInfo rendering = get_rendering(VK_RENDERING_SUSPENDING_BIT);
      vkCmdBeginRendering(commands, &rendering);
      copy = record_copy(commands, target, 0, 4);
      vkCmdEndRendering(commands);
   });
   const VkCommandBuffer resumes = record(graphics, [&](VkCommandBuffer commands) {
      const VkRenderingInfo rendering = get_rendering(VK_RENDERING_RESUMING_BIT);
      vkCmdBeginRendering(commands, &rendering);
      resumed_copy = record_copy(commands, target, 0, 4);
      vkCmdEndRendering(commands);
   });
   submit(graphics, {suspends, resumes});
   uint32_t dropped = 0;
   Report(!try_copy(copy, &dropped, sizeof(dropped)), "a copy in a pass that is suspended has no contents");
   expect_copy("a copy where the pass goes on", resumed_copy, 0x501);

   // One recorded once, whose copy is made again with each submission
   const VkCommandBuffer repeated = AllocateCommands(graphics.pool);
   const VkCommandBufferBeginInfo again = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   Check(vkBeginCommandBuffer(repeated, &again), "vkBeginCommandBuffer");
   copy = record_copy(repeated, target, 0, 4);
   End(repeated);
   for (const uint32_t value : {0x601u, 0x602u})
   {
      submit(graphics, {record(graphics, [&](VkCommandBuffer commands) { Synchronize(commands); fill(commands, target, value); }), repeated});
      expect_copy("a command buffer submitted " + std::string(value == 0x601 ? "once" : "again"), copy, value);
   }

   // ---- The other queues ----

   for (size_t i = 1; i < queues.size(); i++)
   {
      const Queue& other = queues[i];
      const std::string name = "queue family " + std::to_string(other.family);
      const uint32_t value = 0x701 + uint32_t(i) * 16;
      run(other, [&](VkCommandBuffer commands) {
         fill(commands, target, value);
         copy = record_copy(commands, target, 0, 4);
         Synchronize(commands);
         MoveBuffer(commands, target, other.family, graphics.family, true);
         Report(record_copy(commands, target, 0, 4) < 0, "a buffer that " + name + " has released is refused");
      });
      expect_copy("a copy on " + name, copy, value);
      run(graphics, [&](VkCommandBuffer commands) {
         MoveBuffer(commands, target, other.family, graphics.family, false);
         copy = record_copy(commands, target, 0, 4);
      });
      expect_copy("one after " + name + " released it", copy, value);
   }

   // ---- What can't be read ----

   {
      const auto refuses = [&](const char* what, VkBuffer buffer, VkDeviceSize offset = 0) {
         run_frame([&](VkCommandBuffer commands) {
            uint32_t value = 0;
            const bool found = read_buffer(commands, buffer, offset, &value, sizeof(value));
            Report(!found && record_copy(commands, buffer, offset, 4) < 0, what);
         });
      };
      refuses("a range that ends after the buffer", output, OUTPUT_SIZE - 2);
      if (features.sparseBinding)
      {
         const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT, .size = 65536, .usage = STORAGE};
         refuses("a sparse buffer", CREATE(Buffer, info));
      }
      const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 4096, .usage = STORAGE};
      refuses("a buffer without memory", CREATE(Buffer, info));
      const VkExternalMemoryBufferCreateInfo external = {
         .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
      VkBufferCreateInfo external_info = info;
      external_info.pNext = &external;
      const VkPhysicalDeviceExternalBufferInfo external_query = {
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO, .usage = STORAGE, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
      VkExternalBufferProperties external_properties = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
      reinterpret_cast<PFN_vkGetPhysicalDeviceExternalBufferProperties>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceExternalBufferProperties"))(
         physical_device, &external_query, &external_properties);
      if (external_properties.externalMemoryProperties.externalMemoryFeatures)
         refuses("a buffer of external memory without the usage", CREATE(Buffer, external_info));

      // Read until it has contents, and destroyed: they aren't its successor's, which can have its handle
      const VkBufferCreateInfo short_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 512, .usage = WRITTEN};
      const auto create = [&] {
         VkBuffer buffer = VK_NULL_HANDLE;
         Check(vkCreateBuffer(device, &short_info, nullptr, &buffer), "vkCreateBuffer");
         return buffer;
      };
      VkBuffer buffer = create();
      VkMemoryRequirements requirements = {};
      vkGetBufferMemoryRequirements(device, buffer, &requirements);
      const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      cleanup.push_back([memory] { vkFreeMemory(device, memory, nullptr); });
      Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
      uint32_t value = 0;
      bool found = false;
      for (uint32_t i = 0; i < 2 * FRAMES + 2; i++)
         run_frame([&](VkCommandBuffer commands) {
            fill(commands, buffer, 0x801);
            found = read_buffer(commands, buffer, 0, &value, sizeof(value));
            Synchronize(commands);
         });
      Expect("a buffer that is destroyed next", found, value, 0x801);
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      vkDestroyBuffer(device, buffer, nullptr);
      const VkBuffer last = std::exchange(buffer, create());
      for (int i = 0; i < 64 && buffer != last; i++)
      {
         cleanup.push_back([other = buffer] { vkDestroyBuffer(device, other, nullptr); });
         buffer = create();
      }
      Check(vkBindBufferMemory(device, buffer, memory, 0), "vkBindBufferMemory");
      run_frame([&](VkCommandBuffer commands) {
         fill(commands, buffer, 0x802);
         found = read_buffer(commands, buffer, 0, &value, sizeof(value));
      });
      Report(!found, std::string("the next one has nothing of its contents") + (buffer == last ? ", with the same handle" : ""));
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      vkDestroyBuffer(device, buffer, nullptr);
      refuses("a destroyed buffer", buffer);
   }

   // ---- The usage: what a buffer is made with and what its memory is asked for with ----

   {
      const auto check_usage = [&](const std::string& what, VkDeviceSize size, const void* chain) {
         const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = chain, .size = size, .usage = STORAGE | WRITTEN};
         const VkDeviceBufferMemoryRequirements asked_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_BUFFER_MEMORY_REQUIREMENTS, .pCreateInfo = &info};
         VkMemoryRequirements2 asked = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
         vkGetDeviceBufferMemoryRequirements(device, &asked_info, &asked);
         const VkBuffer buffer = CREATE(Buffer, info);
         VkMemoryRequirements requirements = {};
         vkGetBufferMemoryRequirements(device, buffer, &requirements);
         VkBufferUsageFlags created_usage = 0, asked_usage = 0;
         get_usage(size, &created_usage, &asked_usage);
         Report(created_usage == asked_usage && (created_usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) && requirements.size == asked.memoryRequirements.size &&
               requirements.alignment == asked.memoryRequirements.alignment && requirements.memoryTypeBits == asked.memoryRequirements.memoryTypeBits,
            what + " is made as its memory is asked for", Hex(created_usage) + " and " + Hex(asked_usage));
      };
      check_usage("a buffer", 3000, nullptr);
      if (has_usage2)
      {
         const VkBufferUsageFlags2CreateInfoKHR usage = {.sType = VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR, .usage = VK_BUFFER_USAGE_2_TRANSFER_DST_BIT_KHR};
         check_usage("one with 64 bit usages", 5000, &usage);
         const VkBuffer buffer = CreateLocalBuffer(6000, 0, &usage);
         run(graphics, [&](VkCommandBuffer commands) {
            fill(commands, buffer, 0x901);
            copy = record_copy(commands, buffer, 0, 4);
         });
         expect_copy("its copy", copy, 0x901);
      }
   }

   if (mode == "hold")
   {
      printf("ready\n");
      fflush(stdout);
      while (!quit)
         run_frame(nothing);
   }
   DestroyDevice(swapchain.handle);
   EndApp();
}
