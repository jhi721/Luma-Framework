// A presenting Vulkan 1.3 app whose descriptors are in a buffer: Luma's readbacks and debug draw only know what a call reads once its commands are
// submitted. It also asks the layer below (RefuseLayer.cpp) to refuse what Luma creates. LateCheck.py reads it.
// Each frame has, in command buffers of their own: PairCS twice, with a texture each, InSecondaryCS in a secondary one, HeldCS, SwapCS, whose buffer is
// another one every second frame, and a multisampled draw.
// Usage: LateTest.exe nvidia|amd <Luma's vulkan-1.dll>. Runs until its stdin closes, exit code: 0 without errors. Its commands are letters:
// h, r: HeldCS' command buffers aren't submitted, then all of them are in one submit. d: the next render pass anyone creates is refused.
// m: memory is refused with VK_ERROR_TOO_MANY_OBJECTS, then with VK_ERROR_OUT_OF_DEVICE_MEMORY, then no longer.

#include "VulkanApp.hpp"

namespace {
// clang-format off
#define VK_LATE_FUNCTIONS(X) \
   X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkGetBufferDeviceAddress) X(vkGetDescriptorSetLayoutSizeEXT) X(vkGetDescriptorSetLayoutBindingOffsetEXT) \
   X(vkGetDescriptorEXT) X(vkCmdBindDescriptorBuffersEXT) X(vkCmdSetDescriptorBufferOffsetsEXT)
// clang-format on
VK_LATE_FUNCTIONS(DECLARE)

constexpr uint32_t EXTENT = 64;
constexpr uint32_t DRAWN_EXTENT = 512; // A multisampled target of 1 MB once it's resolved, the smallest budget of a read
constexpr VkFormat COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkImageLayout LAYOUT = VK_IMAGE_LAYOUT_GENERAL;
constexpr VkDeviceSize VALUES_SIZE = 1024;

struct Push
{
   float color[4] = {0.5f, 0.25f, 0.125f, 1.f};
   float depth = 0.25f;
};

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
};

std::atomic<bool> holds = false;

VkBool32 VKAPI_CALL OnLateMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   ReportValidationError(*data, data->pMessage);
   return VK_FALSE;
}

void FollowCommands()
{
   const HMODULE layer = GetModuleHandleW(L"RefuseLayer.dll");
   const auto refuse = reinterpret_cast<void (*)(int pass, int framebuffer)>(GetProcAddress(layer, "Refuse"));
   const auto refuse_memory = reinterpret_cast<void (*)(VkResult result)>(GetProcAddress(layer, "RefuseMemory"));
   if (!refuse || !refuse_memory)
      Fail("RefuseLayer.dll", GetLastError());
   std::thread([refuse, refuse_memory] {
      constexpr VkResult REFUSALS[] = {VK_ERROR_TOO_MANY_OBJECTS, VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_SUCCESS};
      size_t refusal = 0;
      for (int command = getchar(); command != EOF; command = getchar())
      {
         if (command == 'h' || command == 'r')
            holds = command == 'h';
         else if (command == 'd')
            refuse(1, 0);
         else if (command == 'm')
            refuse_memory(REFUSALS[refusal++ % std::size(REFUSALS)]);
      }
      quit = true;
   }).detach();
}

Image CreateImage(uint32_t size, VkFormat format, VkImageUsageFlags usage, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT)
{
   VkImageCreateInfo info = GetImageInfo(size, size, format, usage);
   info.samples = samples;
   const VkImage image = CreateBoundImage(info);
   return {image, CreateView(image, format, format == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT)};
}

VkDeviceAddress GetAddress(VkBuffer buffer)
{
   const VkBufferDeviceAddressInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
   return vkGetBufferDeviceAddress(device, &info);
}

// The sets, in a buffer the CPU writes
class Descriptors
{
public:
   static constexpr uint32_t SETS = 5;

   Descriptors()
   {
      VkPhysicalDeviceProperties2 properties2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &properties};
      reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"))(physical_device, &properties2);
      const VkDescriptorSetLayoutBinding bindings[] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
         {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}, {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
      set_layout = CreateSetLayout(bindings, VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
      layout = CreatePipelineLayout({&set_layout, 1});
      vkGetDescriptorSetLayoutSizeEXT(device, set_layout, &set_size);
      const VkDeviceSize alignment = properties.descriptorBufferOffsetAlignment;
      set_size = (set_size + alignment - 1) / alignment * alignment;
      buffer = CreateBuffer(set_size * SETS, VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
      buffer.address = GetAddress(buffer.buffer);
   }

   void WriteImage(uint32_t set, uint32_t binding, const Image& image) const
   {
      const VkDescriptorImageInfo described = {VK_NULL_HANDLE, image.view, LAYOUT};
      const bool sampled = binding == 0;
      Write(set, binding, {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = sampled ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .data = {.pSampledImage = &described}},
         sampled ? properties.sampledImageDescriptorSize : properties.storageImageDescriptorSize);
   }

   void WriteValues(uint32_t set, VkBuffer values) const
   {
      const VkDescriptorAddressInfoEXT described = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT, .address = GetAddress(values), .range = VALUES_SIZE};
      Write(set, 3, {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .data = {.pStorageBuffer = &described}},
         properties.storageBufferDescriptorSize);
   }

   void Dispatch(VkCommandBuffer commands, VkPipeline pipeline, uint32_t set) const
   {
      const VkDescriptorBufferBindingInfoEXT binding = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT, .address = buffer.address, .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT};
      const uint32_t index = 0;
      const VkDeviceSize offset = set_size * set;
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorBuffersEXT(commands, 1, &binding);
      vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &index, &offset);
      vkCmdDispatch(commands, EXTENT / 8, EXTENT / 8, 1);
      // The next one writes the same image
      const VkMemoryBarrier barrier = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
   }

   VkPipeline CreatePipeline(const char* shader) const
   {
      return CreateComputePipeline(layout, LoadShader(shader), shader, nullptr, VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
   }

private:
   void Write(uint32_t set, uint32_t binding, const VkDescriptorGetInfoEXT& info, size_t size) const
   {
      VkDeviceSize offset = 0;
      vkGetDescriptorSetLayoutBindingOffsetEXT(device, set_layout, binding, &offset);
      vkGetDescriptorEXT(device, &info, size, buffer.data + set_size * set + offset);
   }

   VkPhysicalDeviceDescriptorBufferPropertiesEXT properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT};
   VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkDeviceSize set_size = 0;
   Buffer buffer;
};

// A buffer that lives for two frames: the next one has the other half of the memory
class SwappedValues
{
public:
   SwappedValues()
   {
      const VkBuffer probe = Create();
      VkMemoryRequirements requirements = {};
      vkGetBufferMemoryRequirements(device, probe, &requirements);
      vkDestroyBuffer(device, probe, nullptr);
      half = (requirements.size + requirements.alignment - 1) / requirements.alignment * requirements.alignment;
      requirements.size = half * 2;
      constexpr VkMemoryAllocateFlagsInfo WITH_ADDRESS = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
      memory = Allocate(requirements, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &WITH_ADDRESS);
      cleanup.push_back([this] {
         vkDestroyBuffer(device, buffer, nullptr);
         vkFreeMemory(device, memory, nullptr);
      });
      void* data = nullptr;
      Check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &data), "vkMapMemory");
      std::fill_n(static_cast<float*>(data), requirements.size / sizeof(float), 0.5f);
   }

   // The GPU is done with the last one
   VkBuffer Swap()
   {
      vkDestroyBuffer(device, buffer, nullptr);
      buffer = Create();
      Check(vkBindBufferMemory(device, buffer, memory, half * (count++ % 2)), "vkBindBufferMemory");
      return buffer;
   }

private:
   static VkBuffer Create()
   {
      const VkBufferCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = VALUES_SIZE, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
      VkBuffer created = VK_NULL_HANDLE;
      Check(vkCreateBuffer(device, &info, nullptr, &created), "vkCreateBuffer");
      return created;
   }

   VkDeviceMemory memory = VK_NULL_HANDLE;
   VkDeviceSize half = 0;
   VkBuffer buffer = VK_NULL_HANDLE;
   uint32_t count = 0;
};

// A multisampled color and depth
class Drawn
{
public:
   Drawn()
   {
      layout = CreatePipelineLayout({}, {VK_SHADER_STAGE_ALL, 0, sizeof(Push)});
      GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("FillVS"), "FillVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("ColorPS"), "ColorPS"));
      const VkPipelineRenderingCreateInfo rendering = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &FORMAT, .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT};
      state.info.pNext = &rendering;
      state.multisample.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
      state.depth_stencil.depthTestEnable = state.depth_stencil.depthWriteEnable = VK_TRUE;
      state.depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
      pipeline = state.Create();
   }

   void Draw(VkCommandBuffer commands) const
   {
      Transition(commands, color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      Transition(commands, depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_ASPECT_DEPTH_BIT);
      const auto attach = [](const Image& image, VkImageLayout layout) {
         return VkRenderingAttachmentInfo{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
            .imageView = image.view,
            .imageLayout = layout,
            .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      };
      const VkRenderingAttachmentInfo color_attachment = attach(color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      const VkRenderingAttachmentInfo depth_attachment = attach(depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
      const VkRect2D area = {{0, 0}, {DRAWN_EXTENT, DRAWN_EXTENT}};
      const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .renderArea = area,
         .layerCount = 1,
         .colorAttachmentCount = 1,
         .pColorAttachments = &color_attachment,
         .pDepthAttachment = &depth_attachment};
      const VkViewport viewport = {0.f, 0.f, float(DRAWN_EXTENT), float(DRAWN_EXTENT), 0.f, 1.f};
      const Push push;
      vkCmdBeginRendering(commands, &rendering);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      vkCmdSetViewport(commands, 0, 1, &viewport);
      vkCmdSetScissor(commands, 0, 1, &area);
      vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_ALL, 0, sizeof(push), &push);
      vkCmdDraw(commands, 3, 1, 0, 0);
      vkCmdEndRendering(commands);
   }

private:
   static constexpr VkFormat FORMAT = VK_FORMAT_R8G8B8A8_UNORM;
   Image color = CreateImage(DRAWN_EXTENT, FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SAMPLE_COUNT_4_BIT);
   Image depth = CreateImage(DRAWN_EXTENT, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_SAMPLE_COUNT_4_BIT);
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
};

void CreateLateDevice(uint32_t family)
{
   VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffer = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT, .descriptorBuffer = VK_TRUE};
   VkPhysicalDeviceVulkan12Features features12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &descriptor_buffer, .bufferDeviceAddress = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &features12, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE};
   const char* const extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME};
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = uint32_t(std::size(extensions)),
      .ppEnabledExtensionNames = extensions});
   VK_LATE_FUNCTIONS(LOAD_DEVICE)
}
} // namespace

int main(int argc, char** argv)
{
   if (argc < 3)
      Fail("usage: nvidia|amd <Luma's vulkan-1.dll>", argc);
   if (!LoadLibraryA(argv[2]))
      Fail("Luma's vulkan-1.dll", GetLastError());
   CreateInstance("Late", VK_API_VERSION_1_3, &OnLateMessage, {VALIDATION_LAYER, "VK_LAYER_LUMA_refuse"});
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   CreateLateDevice(family);
   FollowCommands();
   const VkQueue queue = GetQueue(family);
   const VkCommandPool pool = CreateCommandPool(family);
   const VkFence fence = CreateFence();
   const VkSemaphore acquired = CreateSemaphoreObject();
   WindowSwapchain window = {.window = CreateAppWindow(L"Luma late descriptors test", EXTENT, EXTENT)};
   window.surface = CreateSurface(window.window, family);
   window.Create(EXTENT, EXTENT);

   // What PairCS' two calls and InSecondaryCS read, and what every dispatch writes
   constexpr VkClearColorValue COLORS[] = {{{0.25f, 0.f, 0.f, 1.f}}, {{0.f, 0.5f, 0.f, 1.f}}, {{0.f, 0.f, 0.75f, 1.f}}};
   Image sources[std::size(COLORS)];
   for (Image& source : sources)
      source = CreateImage(EXTENT, COLOR_FORMAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   const Image output = CreateImage(EXTENT, COLOR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT);
   const Descriptors descriptors;

   enum Set : uint32_t
   {
      FirstOfPair,
      SecondOfPair,
      InSecondary,
      Held,
      Swapped,
   };

   for (const uint32_t set : {FirstOfPair, SecondOfPair, InSecondary})
      descriptors.WriteImage(set, 0, sources[set]);
   descriptors.WriteImage(Held, 0, sources[1]);
   for (uint32_t set = 0; set < Descriptors::SETS; set++)
      descriptors.WriteImage(set, 2, output);
   const VkPipeline pair = descriptors.CreatePipeline("PairCS"), in_secondary = descriptors.CreatePipeline("InSecondaryCS"), held = descriptors.CreatePipeline("HeldCS"),
                    swap = descriptors.CreatePipeline("SwapCS");
   const Drawn drawn;
   static SwappedValues values; // For the cleanup

   std::vector<VkCommandBuffer> kept; // HeldCS', not submitted yet
   std::vector<VkCommandBuffer> next; // The next frame's, which runs `last_secondary`
   VkCommandBuffer last_secondary = VK_NULL_HANDLE;
   for (uint32_t frame = 0; !quit; frame++)
   {
      PumpMessages();
      if (frame % 2 == 0)
         descriptors.WriteValues(Swapped, values.Swap());
      const uint32_t image = window.Acquire(acquired);
      std::vector<VkCommandBuffer> submitted;
      const auto record = [&](std::vector<VkCommandBuffer>& list, const auto& commands_of) {
         const VkCommandBuffer commands = AllocateCommands(pool);
         Begin(commands);
         commands_of(commands);
         End(commands);
         list.push_back(commands);
      };
      if (frame == 0)
      {
         record(submitted, [&](VkCommandBuffer commands) {
            for (size_t i = 0; i < std::size(sources); i++)
            {
               Transition(commands, sources[i].image, VK_IMAGE_LAYOUT_UNDEFINED, LAYOUT);
               vkCmdClearColorImage(commands, sources[i].image, LAYOUT, &COLORS[i], 1, &COLOR_RANGE);
               Transition(commands, sources[i].image, LAYOUT, LAYOUT);
            }
            Transition(commands, output.image, VK_IMAGE_LAYOUT_UNDEFINED, LAYOUT);
         });
      }
      record(submitted, [&](VkCommandBuffer commands) { descriptors.Dispatch(commands, pair, FirstOfPair); });
      record(submitted, [&](VkCommandBuffer commands) { descriptors.Dispatch(commands, pair, SecondOfPair); });
      submitted.append_range(std::exchange(next, {}));
      const VkCommandBuffer secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
      Begin(secondary, &inheritance, false);
      descriptors.Dispatch(secondary, in_secondary, InSecondary);
      End(secondary);
      // One that would have run it is recorded again without it, and is done a frame before it runs
      const VkCommandBuffer dropped = AllocateCommands(pool);
      Begin(dropped);
      vkCmdExecuteCommands(dropped, 1, &secondary);
      End(dropped);
      Begin(dropped);
      End(dropped);
      const VkSubmitInfo dropped_submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &dropped};
      Check(vkQueueSubmit(queue, 1, &dropped_submit, VK_NULL_HANDLE), "vkQueueSubmit");
      record(next, [&](VkCommandBuffer commands) { vkCmdExecuteCommands(commands, 1, &secondary); });
      record(submitted, [&](VkCommandBuffer commands) { descriptors.Dispatch(commands, swap, Swapped); });
      record(submitted, [&](VkCommandBuffer commands) { drawn.Draw(commands); });
      record(kept, [&](VkCommandBuffer commands) { descriptors.Dispatch(commands, held, Held); });
      if (!holds)
         submitted.append_range(std::exchange(kept, {}));
      record(submitted, [&](VkCommandBuffer commands) { ClearForPresent(commands, window.images[image]); });

      constexpr VkPipelineStageFlags WAIT = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &acquired,
         .pWaitDstStageMask = &WAIT,
         .commandBufferCount = uint32_t(submitted.size()),
         .pCommandBuffers = submitted.data(),
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &window.rendered[image]};
      Check(vkQueueSubmit(queue, 1, &submit, fence), "vkQueueSubmit");
      Present(queue, window.handle, image, window.rendered[image]);
      // One frame in flight: the next one can destroy what this one read
      WaitAndReset(fence);
      vkFreeCommandBuffers(device, pool, uint32_t(submitted.size()), submitted.data());
      const VkCommandBuffer done = std::exchange(last_secondary, secondary);
      vkFreeCommandBuffers(device, pool, 1, &done);
      vkFreeCommandBuffers(device, pool, 1, &dropped);
   }
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   DestroyDevice(window.handle);
   EndApp();
}
