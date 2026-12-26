// How the contents of Luma's textures get to the GPU: before what uses them, on the graphics queue and on one without graphics, and without holding up
// a submit of the app's that others wait for. Then with little memory (PresentLayer.cpp refuses it), and Luma's copy of a depth whose stencil has
// another layout, and the textures nothing uses any more. And the pool of Luma's temporaries.
// Usage: UploadTest.exe nvidia|amd <the module's vulkan-1.dll>. Exit code: the failures.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "PresentLayer.hpp"
#include "Steps.hpp"

namespace {
// clang-format off
#define VK_UPLOAD_FUNCTIONS(X) \
   X(vkUnmapMemory) X(vkSignalSemaphore) X(vkWaitSemaphores) X(vkCmdBeginRendering) X(vkCmdEndRendering)
// clang-format on
VK_UPLOAD_FUNCTIONS(DECLARE)

constexpr uint32_t TARGET_SIZE = 64;
constexpr VkImageLayout REST = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL; // Of Luma's textures

struct Queue
{
   VkQueue handle = VK_NULL_HANDLE;
   VkCommandPool pool = VK_NULL_HANDLE;
};

template <typename Function>
Function Get(HMODULE module, const char* name)
{
   const auto function = reinterpret_cast<Function>(GetProcAddress(module, name));
   if (!function)
      Fail(name, 0);
   return function;
}

// From `layout` and back, its first texels
void CopyOut(VkCommandBuffer commands, VkImage image, const Buffer& to, VkImageLayout layout = REST, VkImageAspectFlags aspects = VK_IMAGE_ASPECT_COLOR_BIT)
{
   Transition(commands, image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, aspects);
   const VkBufferImageCopy region = {.imageSubresource = {aspects, 0, 0, 1}, .imageExtent = {TARGET_SIZE, TARGET_SIZE, 1}};
   vkCmdCopyImageToBuffer(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to.buffer, 1, &region);
   Transition(commands, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, layout, aspects);
   const VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
}

void ExpectValue(const std::string& what, const Buffer& buffer, float wanted)
{
   float first = 0.f, last = 0.f;
   memcpy(&first, buffer.data, sizeof(first));
   memcpy(&last, buffer.data + (TARGET_SIZE * TARGET_SIZE - 1) * sizeof(float), sizeof(last));
   const bool passed = first == wanted && last == wanted;
   Report(passed, what, passed ? "" : std::to_string(first) + " and " + std::to_string(last) + " instead of " + std::to_string(wanted));
}

// Waits for the value, without commands, or runs them and signals it
void SubmitTimeline(VkQueue queue, VkSemaphore timeline, uint64_t wait, VkCommandBuffer commands, uint64_t signal)
{
   constexpr VkPipelineStageFlags STAGES = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const VkTimelineSemaphoreSubmitInfo values = {.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
      .waitSemaphoreValueCount = wait ? 1u : 0u,
      .pWaitSemaphoreValues = &wait,
      .signalSemaphoreValueCount = signal ? 1u : 0u,
      .pSignalSemaphoreValues = &signal};
   const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .pNext = &values,
      .waitSemaphoreCount = wait ? 1u : 0u,
      .pWaitSemaphores = &timeline,
      .pWaitDstStageMask = &STAGES,
      .commandBufferCount = commands ? 1u : 0u,
      .pCommandBuffers = &commands,
      .signalSemaphoreCount = signal ? 1u : 0u,
      .pSignalSemaphores = &timeline};
   Check(vkQueueSubmit(queue, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit");
}

void SignalFromHost(VkSemaphore timeline, uint64_t value)
{
   const VkSemaphoreSignalInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = timeline, .value = value};
   Check(vkSignalSemaphore(device, &info), "vkSignalSemaphore");
}

void WaitForValue(VkSemaphore timeline, uint64_t value)
{
   const VkSemaphoreWaitInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &timeline, .pValues = &value};
   Check(vkWaitSemaphores(device, &info, 10'000'000'000), "vkWaitSemaphores");
}

// In pages of their own, which Luma takes for an upscaler's. The checks after the calls prevent tail calls: the return addresses have to be in these pages.
#pragma code_seg(push, ".upscaler")

__declspec(noinline) bool MapAsUpscaler(PFN_vkMapMemory map, VkDeviceMemory memory)
{
   void* data = nullptr;
   return map(device, memory, 0, VK_WHOLE_SIZE, 0, &data) == VK_SUCCESS && data;
}

__declspec(noinline) bool UnmapAsUpscaler(PFN_vkUnmapMemory unmap, VkDeviceMemory memory)
{
   unmap(device, memory);
   return device != VK_NULL_HANDLE;
}

#pragma code_seg(pop)

// Whether the submit comes back while the GPU's work waits for the timeline. If it doesn't, the value from here lets it.
bool ReturnsAtOnce(const std::function<void()>& submit, VkSemaphore timeline, uint64_t value)
{
   std::atomic<bool> returned = false;
   std::thread thread([&] {
      submit();
      returned = true;
   });
   const uint64_t start = GetTickCount64();
   while (!returned && GetTickCount64() - start < 2000)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
   const bool result = returned;
   if (!result)
      SignalFromHost(timeline, value);
   thread.join();
   return result;
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>", argc);
   SetEnvironmentVariableA("LUMA_TEST_UPLOADS", "1"); // Without the draw test's events
   const HMODULE luma = LoadLibraryA(argv[2]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   const auto get_texture = Get<VkImage (*)(const char*, uint32_t, float)>(luma, "LumaUploadTexture");
   const auto use = Get<void (*)(VkCommandBuffer, const char*)>(luma, "LumaUploadUse");
   const auto count = Get<int (*)(const char*)>(luma, "LumaUploadCount");
   const auto get_transient = Get<VkImage (*)(VkCommandBuffer, uint32_t, VkFormat, VkImageUsageFlags)>(luma, "LumaUploadTransient");
   const auto get_transients = Get<TransientStats (*)()>(luma, "LumaUploadTransientStats");
   const auto invalidate = Get<void (*)()>(luma, "LumaUploadInvalidate");
   const auto get_video_memory = Get<int64_t (*)()>(luma, "LumaUploadVideoMemory");
   const auto set_middleware = Get<void (*)(const void*, size_t)>(luma, "LumaUploadMiddleware");
   const auto get_mappings = Get<void (*)(uint32_t*, uint32_t*)>(luma, "LumaUploadMappings");
   const auto copy_depth = Get<VkImage (*)(VkCommandBuffer)>(luma, "LumaUploadDepth");

   CreateInstance("Luma upload test", VK_API_VERSION_1_3, &OnMessage, {"VK_LAYER_LUMA_present", VALIDATION_LAYER});
   const HMODULE layer = GetModuleHandleW(L"PresentLayer.dll");
   const auto refuse_memory = Get<PresentLayerRefuseMemory>(layer, "RefuseMemory");
   const auto count_refusals = Get<PresentLayerCountRefusals>(layer, "CountRefusals");
   const auto lose_device = Get<PresentLayerLoseDeviceAtSubmit>(layer, "LoseDeviceAtSubmit");
   const auto refuse_pool = Get<PresentLayerRefusePool>(layer, "RefusePool");
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily(), compute_family = FindComputeFamily();
   if (compute_family == UINT32_MAX)
      Fail("the gpu has no queue with compute alone", 0);
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan upload test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(family), GetQueueInfo(compute_family)};
   VkPhysicalDeviceVulkan12Features features12 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .separateDepthStencilLayouts = VK_TRUE, .timelineSemaphore = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &features12, .dynamicRendering = VK_TRUE};
   const char* const extension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
   // The video memory the CPU sees can be a small heap that is full
   refuse_memory(VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, 0);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = 2,
      .pQueueCreateInfos = queue_infos,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = &extension});
   VK_UPLOAD_FUNCTIONS(LOAD_DEVICE)
   Report(count_refusals() > 0, "Luma asks for video memory the CPU writes");
   const Queue graphics = {GetQueue(family), CreateCommandPool(family)}, compute = {GetQueue(compute_family), CreateCommandPool(compute_family)};
   swapchain.Create(160, 90);

   const VkCommandBuffer frame = AllocateCommands(graphics.pool);
   const VkSemaphore acquired = CreateSemaphoreObject();
   const VkFence fence = CreateFence();
   const auto present = [&](int count) {
      for (int i = 0; i < count; i++)
      {
         PumpMessages();
         const uint32_t image = swapchain.Acquire(acquired);
         Begin(frame);
         ClearForPresent(frame, swapchain.images[image]);
         End(frame);
         Submit(graphics.handle, frame, acquired, swapchain.rendered[image], fence);
         Present(graphics.handle, swapchain.handle, image, swapchain.rendered[image]);
         WaitAndReset(fence);
      }
   };
   const auto record = [](const Queue& queue, const std::function<void(VkCommandBuffer)>& commands) {
      const VkCommandBuffer made = AllocateCommands(queue.pool);
      Begin(made);
      commands(made);
      End(made);
      return made;
   };
   const auto run = [&](const std::function<void(VkCommandBuffer)>& commands) {
      Submit(graphics.handle, record(graphics, commands), VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
      WaitAndReset(fence);
   };
   const auto nothing = [](VkCommandBuffer) {};
   const Buffer texels = CreateBuffer(TARGET_SIZE * TARGET_SIZE * sizeof(float), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   const Buffer other_texels = CreateBuffer(TARGET_SIZE * TARGET_SIZE * sizeof(float), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   const auto read = [&](const char* name, VkImage image, const Buffer& to) {
      return [&use, name, image, &to](VkCommandBuffer commands) {
         use(commands, name);
         CopyOut(commands, image, to);
      };
   };

   present(1);
   run(read("test_upload", get_texture("test_upload", TARGET_SIZE, 0.25f), texels));
   ExpectValue("an upload without video memory the CPU writes", texels, 0.25f);

   // The graphics queue waits for a value that a later submit to the other one signals, and an upload waits behind it
   const VkSemaphoreTypeCreateInfo timeline_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   const VkSemaphore timeline = CreateSemaphoreObject(&timeline_info);
   SubmitTimeline(graphics.handle, timeline, 1, VK_NULL_HANDLE, 0);
   const VkCommandBuffer behind = record(graphics, read("test_upload_graphics", get_texture("test_upload_graphics", TARGET_SIZE, 0.5f), texels));
   Submit(graphics.handle, behind, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
   const VkCommandBuffer signals = record(compute, nothing);
   const bool returned = ReturnsAtOnce([&] { SubmitTimeline(compute.handle, timeline, 0, signals, 2); }, timeline, 1);
   Report(returned, "the submit an upload of another queue waits for", returned ? "" : "it waited for the upload");
   WaitForValue(timeline, 2);
   WaitAndReset(fence);
   ExpectValue("the upload behind it", texels, 0.5f);

   // The other queue uses one that the graphics queue uploads, in a secondary command buffer: the GPU waits, the app doesn't
   SubmitTimeline(graphics.handle, timeline, 3, VK_NULL_HANDLE, 0);
   const VkImage shared = get_texture("test_upload_compute", TARGET_SIZE, 0.75f);
   Submit(graphics.handle, record(graphics, nothing), VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
   const VkCommandBuffer secondary = AllocateCommands(compute.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
   Begin(secondary, &inheritance, false);
   read("test_upload_compute", shared, texels)(secondary);
   End(secondary);
   const VkCommandBuffer primary = record(compute, [&](VkCommandBuffer commands) { vkCmdExecuteCommands(commands, 1, &secondary); });
   if (ReturnsAtOnce([&] { Submit(compute.handle, primary, VK_NULL_HANDLE, VK_NULL_HANDLE, fence); }, timeline, 3))
   {
      Report(vkGetFenceStatus(device, fence) == VK_NOT_READY, "the queue waits for an upload of the other one that it uses");
      SignalFromHost(timeline, 3);
   }
   else
      Report(false, "a submit that uses an upload of the other queue", "it waited for the upload");
   WaitAndReset(fence);
   ExpectValue("what it reads then", texels, 0.75f);

   // No memory for the staging buffer of a large one: it's zero until there is, and the one next to it is there
   constexpr uint32_t LARGE = 1024;
   refuse_memory(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VkDeviceSize(LARGE) * LARGE * sizeof(float));
   const VkImage large = get_texture("test_upload_large", LARGE, 0.375f), beside = get_texture("test_upload_beside", TARGET_SIZE, 0.125f);
   run([&](VkCommandBuffer commands) {
      read("test_upload_beside", beside, texels)(commands);
      read("test_upload_large", large, other_texels)(commands);
   });
   Report(count_refusals() > 0, "the memory of a large upload is refused");
   ExpectValue("the upload next to it", texels, 0.125f);
   ExpectValue("the large one without memory", other_texels, 0.f);
   refuse_memory(0, 0);
   present(3);
   run(read("test_upload_large", large, other_texels));
   ExpectValue("the large one once there is memory", other_texels, 0.375f);

   // Another queue has the zero one, in work that hasn't run when there is memory: it stays as it is, and the texture is another image
   refuse_memory(VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VkDeviceSize(LARGE) * LARGE * sizeof(float));
   const auto get_shared = [&] { return get_texture("test_upload_shared", LARGE, 0.4375f); };
   const VkImage zero = get_shared();
   run(read("test_upload_shared", zero, other_texels));
   ExpectValue("one that two queues use, without memory", other_texels, 0.f);
   memset(texels.data, 0xFF, sizeof(float));
   SubmitTimeline(compute.handle, timeline, 4, record(compute, read("test_upload_shared", zero, texels)), 5);
   refuse_memory(0, 0);
   present(3);
   const VkImage uploaded = get_shared();
   run(read("test_upload_shared", uploaded, other_texels));
   Report(uploaded != zero, "its contents once there is memory", uploaded != zero ? "are in another image" : "are in the one the other queue reads");
   ExpectValue("the texture then", other_texels, 0.4375f);
   SignalFromHost(timeline, 4);
   WaitForValue(timeline, 5);
   ExpectValue("what the other queue read", texels, 0.f);
   Submit(compute.handle, record(compute, read("test_upload_shared", uploaded, texels)), VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
   WaitAndReset(fence);
   ExpectValue("and reads next", texels, 0.4375f);

   // A submission of Luma's that fails, with nothing in it that the app uses yet
   const VkImage later = get_texture("test_upload_later", TARGET_SIZE, 0.625f);
   const VkCommandBuffer empty = record(graphics, nothing);
   refuse_pool();
   Submit(graphics.handle, empty, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
   WaitAndReset(fence);
   present(3);
   run(read("test_upload_later", later, texels));
   ExpectValue("an upload after a failed submission", texels, 0.625f);

   // A pass whose depth and stencil have a layout each. The copy leaves both as they are: the validation layer knows what they were.
   constexpr VkImageAspectFlags DEPTH = VK_IMAGE_ASPECT_DEPTH_BIT, STENCIL = VK_IMAGE_ASPECT_STENCIL_BIT;
   constexpr VkImageLayout DEPTH_LAYOUT = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, STENCIL_LAYOUT = VK_IMAGE_LAYOUT_STENCIL_READ_ONLY_OPTIMAL;
   constexpr VkFormat DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT_S8_UINT;
   const VkImage depth = CreateBoundImage(GetImageInfo(TARGET_SIZE, TARGET_SIZE, DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
   const VkRenderingAttachmentInfo depth_attachment = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = CreateView(depth, DEPTH_FORMAT, DEPTH | STENCIL),
      .imageLayout = DEPTH_LAYOUT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
   VkRenderingAttachmentInfo stencil_attachment = depth_attachment;
   stencil_attachment.imageLayout = STENCIL_LAYOUT;
   const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}},
      .layerCount = 1,
      .pDepthAttachment = &depth_attachment,
      .pStencilAttachment = &stencil_attachment};
   run([&](VkCommandBuffer commands) {
      Transition(commands, depth, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, DEPTH | STENCIL);
      const VkClearDepthStencilValue value = {0.25f, 7};
      const VkImageSubresourceRange range = {DEPTH | STENCIL, 0, 1, 0, 1};
      vkCmdClearDepthStencilImage(commands, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
      Transition(commands, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, DEPTH_LAYOUT, DEPTH);
      Transition(commands, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, STENCIL_LAYOUT, STENCIL);
      vkCmdBeginRendering(commands, &rendering);
      const VkImage copy = copy_depth(commands);
      vkCmdEndRendering(commands);
      if (copy == VK_NULL_HANDLE)
         Fail("Luma's copy of the depth", 0);
      // Luma's rests in one layout
      Transition(commands, copy, REST, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DEPTH | STENCIL);
      const VkBufferImageCopy region = {.imageSubresource = {DEPTH, 0, 0, 1}, .imageExtent = {TARGET_SIZE, TARGET_SIZE, 1}};
      vkCmdCopyImageToBuffer(commands, copy, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, texels.buffer, 1, &region);
      Transition(commands, copy, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, REST, DEPTH | STENCIL);
      CopyOut(commands, depth, other_texels, STENCIL_LAYOUT, STENCIL);
   });
   ExpectValue("Luma's copy of a depth whose stencil has another layout", texels, 0.25f);
   Report(other_texels.data[0] == std::byte(7) && other_texels.data[TARGET_SIZE * TARGET_SIZE - 1] == std::byte(7), "its stencil");

   // What nothing used for a while is released, unless a command buffer keeps it
   const auto get_idle = [&](float value) { return get_texture("test_idle", TARGET_SIZE, value); };
   const VkCommandBuffer user = AllocateCommands(graphics.pool);
   const auto forget = [](VkCommandBuffer commands) {
      Begin(commands);
      End(commands);
   };
   const auto record_idle = [&](float value) {
      Begin(user);
      read("test_idle", get_idle(value), texels)(user);
      End(user);
   };
   const auto submit_idle = [&] {
      Submit(graphics.handle, user, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
      WaitAndReset(fence);
      forget(user);
   };
   record_idle(0.25f);
   submit_idle();
   ExpectValue("a texture that can be released", texels, 0.25f);
   present(IDLE_FRAMES - 2);
   record_idle(0.5f);
   submit_idle();
   ExpectValue("used again in time, it's the same", texels, 0.25f);
   present(IDLE_FRAMES + 1);
   Report(count("test_idle") == 0 && count("test_upload") == 1, "released once nothing used it, unlike the one that didn't ask for it");
   record_idle(0.5f);
   submit_idle();
   ExpectValue("back, it has its new contents", texels, 0.5f);
   record_idle(0.5f);
   memset(texels.data, 0, sizeof(float));
   present(3 * IDLE_FRAMES);
   Report(count("test_idle") == 1, "one that a command buffer keeps stays");
   submit_idle();
   ExpectValue("what the command buffer reads then", texels, 0.5f);
   present(2 * IDLE_FRAMES);
   Report(count("test_idle") == 0, "until it's recorded again");

   // Temporaries: another one while a command buffer has the first, the same one once it's recorded again
   {
      constexpr VkFormat R32 = VK_FORMAT_R32_SFLOAT;
      constexpr VkImageUsageFlags STORAGE = VK_IMAGE_USAGE_STORAGE_BIT;
      const VkCommandBuffer first = AllocateCommands(graphics.pool), second = AllocateCommands(graphics.pool);
      const TransientStats before = get_transients();
      const auto get = [&](VkCommandBuffer commands) { return get_transient(commands, TARGET_SIZE, R32, STORAGE); };
      const auto submit = [&](VkCommandBuffer commands) {
         Submit(graphics.handle, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, fence);
         WaitAndReset(fence);
      };
      const auto expect_count = [&](const char* what, uint32_t wanted, uint64_t hits, uint64_t misses) {
         const TransientStats now = get_transients();
         const bool passed = now.textures - before.textures == wanted && now.hits - before.hits == hits && now.misses - before.misses == misses &&
            now.bytes - before.bytes >= uint64_t(wanted) * TARGET_SIZE * TARGET_SIZE && now.kept_textures == before.kept_textures;
         Report(passed, what, std::to_string(now.textures - before.textures) + " temporaries, " + std::to_string(now.hits - before.hits) + " hits, " + std::to_string(now.misses - before.misses) + " misses, " + std::to_string(now.kept_textures - before.kept_textures) + " kept ones");
      };
      Begin(first);
      const VkImage a = get(first), b = get(first);
      // Written as a pass does: the validation layer knows its layouts
      Transition(first, a, REST, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      const VkClearColorValue color = {{0.5f}};
      const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
      vkCmdClearColorImage(first, a, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
      Transition(first, a, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, REST);
      CopyOut(first, a, texels);
      End(first);
      Begin(second);
      const VkImage c = get(second);
      End(second);
      Report(a && b && c && a != b && a != c && b != c, "a temporary each while the command buffers have them");
      expect_count("they are counted as temporaries", 3, 0, 3);
      submit(first);
      ExpectValue("a temporary's contents", texels, 0.5f);
      submit(second);
      present(1);
      Begin(second);
      const VkImage again = get(second);
      Report(again == c, "the one it had, once it's recorded again: the other's stay with it after the GPU is done, it may be submitted again");
      expect_count("a hit", 3, 1, 3);
      const VkImage other_usage = get_transient(second, TARGET_SIZE, R32, 0), other_size = get_transient(second, TARGET_SIZE / 2, R32, STORAGE),
                    other_format = get_transient(second, TARGET_SIZE, VK_FORMAT_R16G16_SFLOAT, STORAGE);
      Report(other_usage && other_size && other_format, "another usage, size or format");
      const TransientStats others = get_transients();
      Report(others.textures - before.textures == 6 && others.misses - before.misses == 6, "is another temporary");
      Report(!get_transient(second, TARGET_SIZE, VK_FORMAT_BC1_RGB_UNORM_BLOCK, STORAGE) && !get_transient(second, TARGET_SIZE, VK_FORMAT_BC1_RGB_UNORM_BLOCK, STORAGE),
         "none that the device can't have");
      End(second);
      submit(second);
      // At another size they all go, those of a command buffer once it's recorded again
      forget(first);
      invalidate();
      Report(get_transients().textures - before.textures == 4, "an invalidation releases the idle ones");
      Begin(first);
      get(first);
      End(first);
      expect_count("and an old one isn't given again", 5, 1, 7);
      forget(first);
      forget(second);
      present(2); // The clears of the new ones
      invalidate();
      expect_count("the others once their command buffer is recorded again", 0, 1, 7);
   }

   // The memory the budget's numbers count is the device's: what the app takes is in them
   {
      constexpr VkDeviceSize MEGABYTES = 256;
      const int64_t used = get_video_memory();
      const VkImage image = CreateBoundImage(GetImageInfo(8192, 8192, VK_FORMAT_R32_SFLOAT, VK_IMAGE_USAGE_TRANSFER_DST_BIT));
      run([&](VkCommandBuffer commands) { Transition(commands, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL); });
      const int64_t now = get_video_memory();
      Report(used >= 0 && now - used >= int64_t(MEGABYTES) - 32, "the video memory the process uses", std::to_string(used) + " MB, then " + std::to_string(now) + " MB");
   }

   // Threads that record and submit, and all stop now and then for longer than that
   struct Recorder
   {
      VkCommandBuffer commands = VK_NULL_HANDLE;
      VkFence fence = VK_NULL_HANDLE;
      Buffer texels;
   };

   std::vector<Recorder> recorders;
   for (int i = 0; i < 4; i++)
      recorders.push_back({AllocateCommands(CreateCommandPool(family)), CreateFence(), CreateBuffer(TARGET_SIZE * TARGET_SIZE * sizeof(float), VK_BUFFER_USAGE_TRANSFER_DST_BIT)});
   constexpr int PAUSE = 2 * IDLE_FRAMES;
   std::mutex queue_mutex;
   std::atomic<int> presents = 0, running = int(recorders.size()), wrong = 0;
   std::vector<std::thread> threads;
   for (const Recorder& recorder : recorders)
      threads.emplace_back([&] {
         for (int i = 0; i < 40; i++)
         {
            if (i % 10 == 9)
            {
               for (const int target = (presents / PAUSE + 2) * PAUSE; presents < target;)
                  std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            Begin(recorder.commands);
            read("test_idle", get_idle(0.75f), recorder.texels)(recorder.commands);
            End(recorder.commands);
            {
               const std::lock_guard lock(queue_mutex);
               Submit(graphics.handle, recorder.commands, VK_NULL_HANDLE, VK_NULL_HANDLE, recorder.fence);
            }
            WaitAndReset(recorder.fence);
            float value = 0.f;
            memcpy(&value, recorder.texels.data, sizeof(value));
            wrong += value != 0.75f;
            forget(recorder.commands); // It keeps nothing during the pause
         }
         running--;
      });
   int released = 0;
   for (bool was_there = false; running > 0; presents++)
   {
      std::this_thread::sleep_for(std::chrono::milliseconds(1)); // The threads get the queue: a mutex isn't fair
      const std::lock_guard lock(queue_mutex);
      present(1);
      const bool is_there = count("test_idle") > 0;
      released += was_there && !is_there;
      was_there = is_there;
   }
   for (std::thread& thread : threads)
      thread.join();
   Report(wrong == 0 && released > 0, "several threads get, use and lose it", std::to_string(wrong) + " wrong values, released " + std::to_string(released) + " times");
   present(IDLE_FRAMES + 1);
   Report(count("test_idle") == 0, "and it's released after them");

   // The game's events of its mappings, not of an upscaler's. By the device's functions, and by the loader's exports.
   {
      VkMemoryRequirements requirements = {.size = 256, .memoryTypeBits = UINT32_MAX};
      const VkDeviceMemory memory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
      const auto count_told = [&](PFN_vkMapMemory map, PFN_vkUnmapMemory unmap) {
         uint32_t mapped = 0, unmapped = 0, mapped_then = 0, unmapped_then = 0;
         get_mappings(&mapped, &unmapped);
         Report(MapAsUpscaler(map, memory) && UnmapAsUpscaler(unmap, memory), "a mapping");
         get_mappings(&mapped_then, &unmapped_then);
         return std::pair(mapped_then - mapped, unmapped_then - unmapped);
      };
      const auto export_map = Get<PFN_vkMapMemory>(vulkan, "vkMapMemory");
      const auto export_unmap = Get<PFN_vkUnmapMemory>(vulkan, "vkUnmapMemory");
      constexpr std::pair ONE = {1u, 1u}, NONE = {0u, 0u};
      Report(count_told(vkMapMemory, vkUnmapMemory) == ONE && count_told(export_map, export_unmap) == ONE, "the game's mappings", "are told");
      constexpr uintptr_t PAGE = 4096;
      set_middleware(reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(&MapAsUpscaler) & ~(PAGE - 1)), PAGE);
      Report(count_told(vkMapMemory, vkUnmapMemory) == NONE, "an upscaler's", "aren't");
      Report(count_told(export_map, export_unmap) == NONE, "an upscaler's through the loader", "aren't");
      vkFreeMemory(device, memory, nullptr);
   }

   // At the end, as the device stays lost. Luma logs it once.
   lose_device();
   const auto submit_lost = [&] {
      const VkCommandBuffer commands = record(graphics, nothing);
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
      return vkQueueSubmit(graphics.handle, 1, &submit, VK_NULL_HANDLE);
   };
   const VkResult first = submit_lost(), second = submit_lost();
   Report(first == VK_ERROR_DEVICE_LOST && second == VK_ERROR_DEVICE_LOST, "a submit to a lost device", "is the app's to handle");
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   DestroyDevice(swapchain.handle);
   EndApp();
}
