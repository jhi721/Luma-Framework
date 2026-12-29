// Draws, copies, resolves and clears images Luma upgrades, and ones it can't, and reads what's really in them: 2.5 only stays in an upgraded
// one. The results are checked here, UpgradeCheck.py only reads Luma's log and counters.
// Usage: UpgradeTest.exe nvidia|amd classic|modern <Luma's vulkan-1.dll> on|off|buffer. What's upgraded: everything, nothing, or only the
// swapchain. Presents until its stdin closes. Exit code: 0 without failures and validation errors.
// "resources" first|again, with "off" and VulkanDrawTest's module: images that get another size, in two starts from one folder.
// Then "seeds" first|again, with "buffer": the images Luma knows from the shaders that draw to them, in two starts from one folder.
// Or "first-draw" for one draw to a small image and nothing else, with [no-libraries] [addresses] [swapchain] and any device
// extensions to add (VK_...). "swapchain" makes one first, without presenting: Luma upgrades nothing before it. The loader's own
// vulkan-1.dll as Luma's runs it without Luma. On AMD never two sets of these from one folder, see make_run_folder in Harness.py.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <Windows.h>

#include "VulkanApp.hpp"
// After it, which has the functions of its own
#include "../VulkanDrawTest/Live.hpp"
#include "../VulkanDrawTest/TracedFrame.hpp"

namespace {
// The swapchain's aspect ratio: the rules' size filters take the images for part of the frame
constexpr VkExtent2D SIZE = {64, 36};
constexpr VkExtent3D EXTENT = {SIZE.width, SIZE.height, 1};
constexpr VkExtent2D WINDOW = {640, 360};
constexpr VkFormat COLOR = VK_FORMAT_R8G8B8A8_UNORM;
constexpr VkFormat SRGB = VK_FORMAT_R8G8B8A8_SRGB;
constexpr VkFormat PLAIN = VK_FORMAT_R32_SFLOAT; // Never upgraded
constexpr VkFormat DEPTH = VK_FORMAT_D16_UNORM;
constexpr VkFormat DEPTH_STENCIL = VK_FORMAT_D24_UNORM_S8_UINT;
constexpr VkImageLayout LAYOUT = VK_IMAGE_LAYOUT_GENERAL; // Of every image, all the time
constexpr VkImageUsageFlags TRANSFER = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
constexpr VkImageUsageFlags TARGET = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER;
constexpr VkDeviceSize BUFFER_SIZE = 512 * 1024;

// clang-format off
#define VK_MODERN_FUNCTIONS(X) \
   X(vkGetDeviceImageMemoryRequirements) X(vkCreateRenderPass2) X(vkCmdBeginRenderPass2) X(vkCmdEndRenderPass2) X(vkCmdBeginRendering) X(vkCmdEndRendering) \
   X(vkCmdSetViewportWithCount) X(vkCmdSetScissorWithCount) X(vkCmdPipelineBarrier2) \
   X(vkCmdCopyBufferToImage2) X(vkCmdCopyImageToBuffer2) X(vkCmdCopyImage2) X(vkCmdBlitImage2) X(vkCmdResolveImage2)
#define VK_DESCRIPTOR_BUFFER_FUNCTIONS(X) \
   X(vkGetBufferDeviceAddress) X(vkGetDescriptorSetLayoutSizeEXT) X(vkGetDescriptorSetLayoutBindingOffsetEXT) X(vkGetDescriptorEXT) \
   X(vkCmdBindDescriptorBuffersEXT) X(vkCmdSetDescriptorBufferOffsetsEXT)
// clang-format on
VK_MODERN_FUNCTIONS(DECLARE)
VK_DESCRIPTOR_BUFFER_FUNCTIONS(DECLARE)

struct Color
{
   float values[4] = {};
};

struct Push
{
   Color color;
   float depth = 0.f;
};

constexpr Color BRIGHT = {{2.5f, 0.5f, 0.25f, 1.f}};
constexpr Color GRAY = {{0.25f, 0.25f, 0.25f, 0.25f}}; // Of the clears: what's there when nothing was drawn

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
};

bool modern = false;
bool upgraded = false; // The images
bool upgraded_swapchain = false;
bool has_libraries = false; // VK_EXT_graphics_pipeline_library
bool has_host_copies = false; // VK_EXT_host_image_copy
bool has_maintenance5 = false; // VK_KHR_maintenance5
bool has_identifiers = false; // VK_EXT_shader_module_identifier
bool on_nvidia = false;
bool blits_to_swapchain = false;
bool traces_submits = false; // The first draw alone: each submit says what the driver returned, and how much of it ran
std::vector<std::string_view> expected_errors; // The ids of those the app is about to provoke
HWND window = nullptr;
VkSurfaceKHR surface = VK_NULL_HANDLE;
VkQueue queue = VK_NULL_HANDLE;
VkQueue compute_queue = VK_NULL_HANDLE; // Null: the device has no family for it alone
VkCommandPool pool = VK_NULL_HANDLE;
VkCommandPool compute_pool = VK_NULL_HANDLE;
VkPipelineLayout layout = VK_NULL_HANDLE;
VkDescriptorSet set = VK_NULL_HANDLE;
VkPipeline read_pipeline = VK_NULL_HANDLE;
VkPipeline add_pipeline = VK_NULL_HANDLE;
Buffer results; // What ReadCS writes
Buffer bytes; // Of the copies
VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_4_BIT;

VkBool32 VKAPI_CALL OnUpgradeMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   if (!std::ranges::contains(expected_errors, std::string_view(data->pMessageIdName ? data->pMessageIdName : "")))
      ReportValidationError(*data, data->pMessage);
   return VK_FALSE;
}

// A shader that has a storage image in another format than its view's is only worth a warning to the validation layer
VkBool32 VKAPI_CALL OnUpgradeWarning(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   if (data->pMessageIdName && strcmp(data->pMessageIdName, "Undefined-Value-StorageImage-FormatMismatch-ImageView") == 0)
      ReportValidationError(*data, data->pMessage);
   return VK_FALSE;
}

void Expect(const std::string& name, bool condition, const std::string& detail = {})
{
   Report(condition, name, condition ? "" : detail);
}

// What an image keeps of a value
float Keep(float value, bool is_upgraded = upgraded)
{
   return is_upgraded ? value : std::min(value, 1.f);
}

// ---- Objects ----

VkImageAspectFlags GetAspects(VkFormat format)
{
   if (format == DEPTH_STENCIL)
      return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
   return format == DEPTH ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
}

// The caller's to destroy, as all the objects of the cases: Luma has to forget them too
VkImageView CreateOwnView(VkImage image, VkFormat format)
{
   const VkImageViewCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = {GetAspects(format), 0, 1, 0, 1}};
   VkImageView view = VK_NULL_HANDLE;
   Check(vkCreateImageView(device, &info, nullptr, &view), "vkCreateImageView");
   return view;
}

// What the device has no extension for: UpgradeCheck.py passes it on. `is_known`: the card has it, so its absence is a failure.
void SkipPart(const std::string& name, bool is_known)
{
   if (is_known)
      Expect(name, false, "the device should have the extension");
   else
      printf("  skipped: %s, the device has no extension for it\n", name.c_str());
}

void Barrier(VkCommandBuffer commands)
{
   const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
}

using Record = std::function<void(VkCommandBuffer)>;

constexpr VkDeviceSize MARKERS = BUFFER_SIZE / 2; // In `bytes`

// The same as Run, which doesn't believe the driver: AMD's returned success for submits that left nothing behind. The GPU writes a marker ahead
// of the commands and one after them.
void RunTraced(VkCommandBuffer commands, const Record& record)
{
   static uint32_t count = 0;
   const uint32_t values[] = {0xA0000000u | count, 0xB0000000u | count};
   const VkDeviceSize offset = MARKERS + count * sizeof(values);
   memset(bytes.data + offset, 0, sizeof(values));
   const auto print = [&](const char* what, VkResult result) { printf("  submit %u: %s returned %d\n", count, what, int(result)); };
   Begin(commands);
   vkCmdFillBuffer(commands, bytes.buffer, offset, sizeof(uint32_t), values[0]);
   Barrier(commands);
   record(commands);
   Barrier(commands);
   vkCmdFillBuffer(commands, bytes.buffer, offset + sizeof(uint32_t), sizeof(uint32_t), values[1]);
   Barrier(commands);
   End(commands);
   const VkFence fence = CreateFence();
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
   const VkResult submitted = vkQueueSubmit(queue, 1, &submit, fence);
   print("vkQueueSubmit", submitted);
   Check(submitted, "vkQueueSubmit");
   const VkResult waited = vkWaitForFences(device, 1, &fence, VK_TRUE, 5'000'000'000);
   print("vkWaitForFences", waited);
   const VkResult status = vkGetFenceStatus(device, fence);
   print("vkGetFenceStatus", status);
   uint32_t read[2] = {};
   memcpy(read, bytes.data + offset, sizeof(read));
   printf("  submit %u: the marker ahead of it is %08X (%s), the one after it %08X (%s)\n", count, read[0], read[0] == values[0] ? "ran" : "MISSING", read[1],
      read[1] == values[1] ? "ran" : "MISSING");
   if (waited == VK_TIMEOUT)
      Fail("the submit didn't end", waited);
   Check(waited, "vkWaitForFences");
   Check(status, "vkGetFenceStatus");
   if (memcmp(read, values, sizeof(read)) != 0)
      Fail("the driver returned success for a submit that didn't run whole", count);
   const VkResult idle = vkQueueWaitIdle(queue);
   print("vkQueueWaitIdle", idle);
   Check(idle, "vkQueueWaitIdle");
   count++;
}

// Submitted and finished when it returns
void Run(const Record& record, bool compute = false)
{
   const VkCommandPool from = compute ? compute_pool : pool;
   const VkQueue to = compute ? compute_queue : queue;
   const VkCommandBuffer commands = AllocateCommands(from);
   if (traces_submits)
      return RunTraced(commands, record);
   Begin(commands);
   record(commands);
   Barrier(commands);
   End(commands);
   Submit(to, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
   Check(vkQueueWaitIdle(to), "vkQueueWaitIdle");
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   vkFreeCommandBuffers(device, from, 1, &commands);
}

struct ImageOptions
{
   VkExtent2D size = SIZE;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   VkImageCreateFlags flags = 0;
   const void* chain = nullptr;
   const void* memory_chain = nullptr;
   uint32_t mips = 1;
};

VkImageCreateInfo GetImageInfo(VkFormat format, VkImageUsageFlags usage, const ImageOptions& options)
{
   VkImageCreateInfo info = ::GetImageInfo(options.size.width, options.size.height, format, usage);
   info.pNext = options.chain;
   info.flags = options.flags;
   info.samples = options.samples;
   info.mipLevels = options.mips;
   return info;
}

// Without a layout
Image MakeImage(VkFormat format, VkImageUsageFlags usage = TARGET, const ImageOptions& options = {})
{
   const VkImageCreateInfo info = GetImageInfo(format, usage, options);
   Image image = {.format = format};
   Check(vkCreateImage(device, &info, nullptr, &image.image), "vkCreateImage");
   VkMemoryRequirements requirements = {};
   vkGetImageMemoryRequirements(device, image.image, &requirements);
   VkMemoryDedicatedAllocateInfo dedicated = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .pNext = options.memory_chain, .image = image.image};
   image.memory = Allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, options.memory_chain ? &dedicated : nullptr);
   Check(vkBindImageMemory(device, image.image, image.memory, 0), "vkBindImageMemory");
   if (usage & ~TRANSFER)
      image.view = CreateOwnView(image.image, format);
   return image;
}

Image CreateImage(VkFormat format, VkImageUsageFlags usage = TARGET, const ImageOptions& options = {})
{
   const Image image = MakeImage(format, usage, options);
   Run([&](VkCommandBuffer commands) { Transition(commands, image.image, VK_IMAGE_LAYOUT_UNDEFINED, LAYOUT, GetAspects(format)); });
   return image;
}

void Destroy(const Image& image)
{
   vkDestroyImageView(device, image.view, nullptr);
   vkDestroyImage(device, image.image, nullptr);
   vkFreeMemory(device, image.memory, nullptr);
}

VkPipeline CreateCompute(const char* name)
{
   return CreateComputePipeline(layout, LoadShader(name), name);
}

VkShaderModuleCreateInfo GetModuleInfo(const std::vector<char>& code)
{
   return {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t*>(code.data())};
}

// Its code is in the pipeline's info (VK_KHR_maintenance5)
VkPipeline CreateInlineCompute(const VkShaderModuleCreateInfo& code, const char* name)
{
   VkComputePipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = GetStage(VK_SHADER_STAGE_COMPUTE_BIT, VK_NULL_HANDLE, name), .layout = layout};
   info.stage.pNext = &code;
   VkPipeline pipeline = VK_NULL_HANDLE;
   Check(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), name);
   cleanup.push_back([pipeline] { vkDestroyPipeline(device, pipeline, nullptr); });
   return pipeline;
}

// What a pipeline draws to: a render pass, or formats
struct Targets
{
   VkRenderPass pass = VK_NULL_HANDLE;
   uint32_t subpass = 0;
   std::vector<VkFormat> colors = {COLOR};
   VkFormat depth = VK_FORMAT_UNDEFINED;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
};

// How it's made of pipeline libraries: whole, each subset in one, or the fragment output linked with the others
enum class Linking
{
   None,
   Libraries,
   OwnOutput,
};

// How it gets its viewports and scissors
enum class Rects
{
   Fixed,
   Dynamic,
   WithCount,
};

struct PipelineOptions
{
   bool additive = false;
   const void* chain = nullptr;
   Linking linking = Linking::None;
   const char* pixel = nullptr;
   const char* vertex = "FillVS";
   bool has_modules = true; // Else its code is in its info (VK_KHR_maintenance5)
   Rects rects = Rects::Fixed;
   uint32_t rect_count = 1; // Fixed or dynamic: all the same
   VkViewport viewport = {0.f, 0.f, float(WINDOW.width), float(WINDOW.height), 0.f, 1.f};
   VkRect2D scissor = {{0, 0}, WINDOW};
};

// The pointers a subset doesn't need could be garbage for Vulkan, but the validation layer (1.4.370) reads them in every library, unless they're null
VkPipeline CreateSubset(VkGraphicsPipelineCreateInfo info, VkGraphicsPipelineLibraryFlagsEXT subsets, const std::vector<VkPipeline>& libraries = {})
{
   constexpr VkGraphicsPipelineLibraryFlagsEXT PRE_RASTERIZATION = VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, FRAGMENT = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT;
   constexpr VkGraphicsPipelineLibraryFlagsEXT OUTPUT = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
   const auto drop = [&](auto& pointer, VkGraphicsPipelineLibraryFlagsEXT needed) {
      if (!(subsets & needed))
         pointer = nullptr;
   };
   const VkPipelineShaderStageCreateInfo* const stages = info.pStages;
   drop(info.pVertexInputState, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
   drop(info.pInputAssemblyState, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT);
   drop(info.pViewportState, PRE_RASTERIZATION);
   drop(info.pRasterizationState, PRE_RASTERIZATION);
   drop(info.pStages, PRE_RASTERIZATION | FRAGMENT);
   drop(info.pDepthStencilState, FRAGMENT);
   drop(info.pMultisampleState, FRAGMENT | OUTPUT);
   drop(info.pColorBlendState, OUTPUT);
   info.stageCount = subsets & (PRE_RASTERIZATION | FRAGMENT) ? 1 : 0;
   if (subsets & FRAGMENT)
      info.pStages = &stages[1];
   VkGraphicsPipelineLibraryCreateInfoEXT library = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT, .pNext = info.pNext, .flags = subsets};
   if (subsets)
      info.pNext = &library;
   const VkPipelineLibraryCreateInfoKHR linked = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, .pNext = info.pNext, .libraryCount = uint32_t(libraries.size()), .pLibraries = libraries.data()};
   if (libraries.empty())
      info.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
   else
      info.pNext = &linked;
   VkPipeline pipeline = VK_NULL_HANDLE;
   Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "vkCreateGraphicsPipelines (libraries)");
   return pipeline;
}

VkPipeline CreateLinked(const VkGraphicsPipelineCreateInfo& info, Linking linking)
{
   constexpr VkGraphicsPipelineLibraryFlagsEXT OUTPUT = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
   std::vector<VkPipeline> libraries = {CreateSubset(info, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT),
      CreateSubset(info, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT), CreateSubset(info, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT)};
   if (linking == Linking::Libraries)
      libraries.push_back(CreateSubset(info, OUTPUT));
   VkGraphicsPipelineCreateInfo linked = info;
   if (linking == Linking::Libraries)
      linked.pNext = nullptr;
   const VkPipeline pipeline = CreateSubset(linked, linking == Linking::Libraries ? 0 : OUTPUT, libraries);
   for (const VkPipeline library : libraries)
      vkDestroyPipeline(device, library, nullptr);
   return pipeline;
}

VkPipeline CreatePipeline(const Targets& targets, const PipelineOptions& options = {})
{
   const char* const pixel = options.pixel ? options.pixel : (targets.colors.size() == 2 ? "TwoPS" : "ColorPS");
   VkShaderModule modules[2] = {};
   if (options.has_modules)
   {
      modules[0] = LoadOwnShader(options.vertex);
      modules[1] = LoadOwnShader(pixel);
   }
   const std::vector<char> codes[] = {ReadShader(options.vertex), ReadShader(pixel)};
   const VkShaderModuleCreateInfo inline_codes[] = {GetModuleInfo(codes[0]), GetModuleInfo(codes[1])};
   VkPipelineShaderStageCreateInfo stages[] = {GetStage(VK_SHADER_STAGE_VERTEX_BIT, modules[0], options.vertex), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, modules[1], pixel)};
   for (int i = 0; i < 2 && !options.has_modules; i++)
      stages[i].pNext = &inline_codes[i];
   GraphicsPipelineState state(layout, targets.pass, stages[0], stages[1]);
   const VkViewport fixed_viewports[] = {options.viewport, options.viewport};
   const VkRect2D fixed_scissors[] = {options.scissor, options.scissor};
   const bool fixed = options.rects == Rects::Fixed;
   state.viewports.viewportCount = state.viewports.scissorCount = options.rects == Rects::WithCount ? 0 : options.rect_count;
   state.viewports.pViewports = fixed ? fixed_viewports : nullptr;
   state.viewports.pScissors = fixed ? fixed_scissors : nullptr;
   constexpr VkDynamicState WITH_COUNT[] = {VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT, VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT};
   if (options.rects == Rects::WithCount)
      state.dynamic.pDynamicStates = WITH_COUNT;
   else if (fixed)
      state.info.pDynamicState = nullptr;
   state.multisample.rasterizationSamples = targets.samples;
   state.depth_stencil.depthTestEnable = state.depth_stencil.depthWriteEnable = targets.depth != VK_FORMAT_UNDEFINED;
   state.depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
   for (VkPipelineColorBlendAttachmentState& blend : state.targets)
   {
      blend.blendEnable = options.additive;
      blend.srcColorBlendFactor = blend.dstColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
   }
   state.blend.attachmentCount = uint32_t(targets.colors.size());
   const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .pNext = options.chain,
      .colorAttachmentCount = uint32_t(targets.colors.size()),
      .pColorAttachmentFormats = targets.colors.data(),
      .depthAttachmentFormat = targets.depth};
   state.info.pNext = targets.pass == VK_NULL_HANDLE ? &rendering : options.chain;
   state.info.subpass = targets.subpass;
   VkPipeline pipeline = VK_NULL_HANDLE;
   if (options.linking != Linking::None)
      pipeline = CreateLinked(state.info, options.linking);
   else
      Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &state.info, nullptr, &pipeline), "vkCreateGraphicsPipelines");
   for (const VkShaderModule module : modules)
      vkDestroyShaderModule(device, module, nullptr);
   return pipeline;
}

// ---- Work ----

struct Texels
{
   Color middle;
   Color last;
};

void BindImage(uint32_t binding, const Image& image)
{
   const VkDescriptorImageInfo info = {VK_NULL_HANDLE, image.view, LAYOUT};
   const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = set,
      .dstBinding = binding,
      .descriptorCount = 1,
      .descriptorType = binding == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
      .pImageInfo = &info};
   vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
}

Texels Read(const Image& image)
{
   BindImage(0, image);
   Texels texels;
   memset(results.data, 0xFF, sizeof(texels));
   Run([&](VkCommandBuffer commands) {
      if (traces_submits)
      {
         // Without a shader or a descriptor
         const VkBufferImageCopy whole = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = EXTENT};
         vkCmdCopyImageToBuffer(commands, image.image, LAYOUT, bytes.buffer, 1, &whole);
         Barrier(commands);
      }
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, read_pipeline);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      vkCmdDispatch(commands, 1, 1, 1);
   });
   memcpy(&texels, results.data, sizeof(texels));
   if (traces_submits)
   {
      uint32_t copied = 0, dispatched = 0;
      memcpy(&copied, bytes.data + (SIZE.height / 2 * SIZE.width + SIZE.width / 2) * sizeof(copied), sizeof(copied));
      memcpy(&dispatched, results.data, sizeof(dispatched));
      printf("  the image's middle texel by a copy: %08X, the first word the compute shader wrote: %08X (FFFFFFFF: it wrote nothing)\n", copied, dispatched);
   }
   // The driver says nothing about it
   const auto* const words = reinterpret_cast<const uint32_t*>(&texels);
   if (std::all_of(words, words + sizeof(texels) / sizeof(uint32_t), [](uint32_t word) { return word == UINT32_MAX; }))
      Fail("the compute shader wrote nothing, and the driver returned no error. AMD's does that with its shader cache of this exe's path, when the path ran before with "
           "other device extensions or features (make_run_folder in Harness.py)",
         0);
   return texels;
}

bool IsNear(const Color& texel, const Color& wanted, float tolerance, int channels)
{
   for (int i = 0; i < channels; i++)
   {
      if (!(std::abs(texel.values[i] - wanted.values[i]) <= tolerance))
         return false;
   }
   return true;
}

void ExpectColor(const std::string& name, const Image& image, const Color& wanted, float tolerance = 0.006f)
{
   const Texels texels = Read(image);
   const int channels = image.format == PLAIN || image.format == DEPTH ? 1 : 4;
   char detail[256];
   const float* got = texels.middle.values;
   snprintf(detail, sizeof(detail), "%.6f %.6f %.6f %.6f, last texel's red %.6f, wanted %.6f %.6f %.6f %.6f", got[0], got[1], got[2], got[3], texels.last.values[0],
      wanted.values[0], wanted.values[1], wanted.values[2], wanted.values[3]);
   Expect(name, IsNear(texels.middle, wanted, tolerance, channels) && IsNear(texels.last, wanted, tolerance, channels), detail);
}

// BRIGHT as the image keeps it
Color Bright(bool is_upgraded = upgraded)
{
   Color color = BRIGHT;
   color.values[0] = Keep(color.values[0], is_upgraded);
   return color;
}

void Clear(const Image& image, const Color& color = GRAY)
{
   VkClearColorValue value = {};
   memcpy(value.float32, color.values, sizeof(value.float32));
   Run([&](VkCommandBuffer commands) { vkCmdClearColorImage(commands, image.image, LAYOUT, &value, 1, &COLOR_RANGE); });
}

// All of an attachment, in a pass
void ClearAttachment(VkCommandBuffer commands)
{
   VkClearAttachment clear = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
   memcpy(clear.clearValue.color.float32, BRIGHT.values, sizeof(BRIGHT));
   const VkClearRect rect = {{{0, 0}, SIZE}, 0, 1};
   vkCmdClearAttachments(commands, 1, &clear, 1, &rect);
}

void Draw(VkCommandBuffer commands, VkPipeline pipeline, const Color& color = BRIGHT, float depth = 0.f)
{
   if (pipeline != VK_NULL_HANDLE)
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
   const Push push = {color, depth};
   vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_ALL, 0, sizeof(push), &push);
   vkCmdDraw(commands, 3, 1, 0, 0);
}

struct PassOptions
{
   VkFormat resolve = VK_FORMAT_UNDEFINED;
   VkFormat depth = VK_FORMAT_UNDEFINED;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   uint32_t subpasses = 1;
   VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_LOAD;
   bool second_version = false;
   bool color_last = false; // Of two attachments. The pass is compatible with the one that has it first.
};

// Of one color target, every image stays in LAYOUT
VkRenderPass CreatePass(VkFormat format, const PassOptions& options = {})
{
   const auto attachment = [&](VkFormat attachment_format, VkSampleCountFlagBits attachment_samples) {
      return VkAttachmentDescription{.format = attachment_format, .samples = attachment_samples, .loadOp = options.load, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .initialLayout = LAYOUT, .finalLayout = LAYOUT};
   };
   std::vector<VkAttachmentDescription> attachments = {attachment(format, options.samples)};
   const VkAttachmentReference color = {options.color_last ? 1u : 0u, LAYOUT}, second = {options.color_last ? 0u : 1u, LAYOUT};
   if (options.resolve != VK_FORMAT_UNDEFINED)
      attachments.push_back(attachment(options.resolve, VK_SAMPLE_COUNT_1_BIT));
   if (options.depth != VK_FORMAT_UNDEFINED)
      attachments.push_back(attachment(options.depth, options.samples));
   if (options.color_last)
      std::ranges::reverse(attachments);
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color,
      .pResolveAttachments = options.resolve != VK_FORMAT_UNDEFINED ? &second : nullptr,
      .pDepthStencilAttachment = options.depth != VK_FORMAT_UNDEFINED ? &second : nullptr};
   const VkSubpassDescription subpasses[] = {subpass, subpass};
   const VkSubpassDependency dependency = {0, 1, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, 0};
   VkRenderPass pass = VK_NULL_HANDLE;
   if (options.second_version)
   {
      const VkAttachmentReference2 color2 = {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_REFERENCE_2, .attachment = 0, .layout = LAYOUT, .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT};
      const VkSubpassDescription2 subpass2 = {.sType = VK_STRUCTURE_TYPE_SUBPASS_DESCRIPTION_2, .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color2};
      const VkAttachmentDescription2 attachment2 = {.sType = VK_STRUCTURE_TYPE_ATTACHMENT_DESCRIPTION_2,
         .format = format,
         .samples = options.samples,
         .loadOp = options.load,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = LAYOUT,
         .finalLayout = LAYOUT};
      const VkRenderPassCreateInfo2 info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO_2, .attachmentCount = 1, .pAttachments = &attachment2, .subpassCount = 1, .pSubpasses = &subpass2};
      Check(vkCreateRenderPass2(device, &info, nullptr, &pass), "vkCreateRenderPass2");
      return pass;
   }
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = uint32_t(attachments.size()),
      .pAttachments = attachments.data(),
      .subpassCount = options.subpasses,
      .pSubpasses = subpasses,
      .dependencyCount = options.subpasses - 1,
      .pDependencies = &dependency};
   Check(vkCreateRenderPass(device, &info, nullptr, &pass), "vkCreateRenderPass");
   return pass;
}

VkFramebuffer CreateFramebuffer(VkRenderPass pass, std::vector<VkImageView> views, VkExtent2D size = SIZE)
{
   const VkFramebufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = pass,
      .attachmentCount = uint32_t(views.size()),
      .pAttachments = views.data(),
      .width = size.width,
      .height = size.height,
      .layers = 1};
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   Check(vkCreateFramebuffer(device, &info, nullptr, &framebuffer), "vkCreateFramebuffer");
   return framebuffer;
}

VkFramebuffer CreateImageless(VkRenderPass pass, VkImageUsageFlags usage, VkFormat format = COLOR)
{
   const VkFramebufferAttachmentImageInfo attachment = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO, .usage = usage, .width = SIZE.width, .height = SIZE.height, .layerCount = 1, .viewFormatCount = 1, .pViewFormats = &format};
   const VkFramebufferAttachmentsCreateInfo attachments = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO, .attachmentImageInfoCount = 1, .pAttachmentImageInfos = &attachment};
   const VkFramebufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .pNext = &attachments,
      .flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT,
      .renderPass = pass,
      .attachmentCount = 1,
      .width = SIZE.width,
      .height = SIZE.height,
      .layers = 1};
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   Check(vkCreateFramebuffer(device, &info, nullptr, &framebuffer), "vkCreateFramebuffer (imageless)");
   return framebuffer;
}

VkRenderPassBeginInfo GetBegin(VkRenderPass pass, VkFramebuffer framebuffer, VkExtent2D size = SIZE)
{
   return {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = pass, .framebuffer = framebuffer, .renderArea = {{0, 0}, size}};
}

void InPass(VkCommandBuffer commands, const VkRenderPassBeginInfo& begin, const Record& record, VkSubpassContents contents = VK_SUBPASS_CONTENTS_INLINE)
{
   vkCmdBeginRenderPass(commands, &begin, contents);
   record(commands);
   vkCmdEndRenderPass(commands);
}

void InPass(VkRenderPass pass, VkFramebuffer framebuffer, const Record& record, VkExtent2D size = SIZE, VkSubpassContents contents = VK_SUBPASS_CONTENTS_INLINE)
{
   Run([&](VkCommandBuffer commands) { InPass(commands, GetBegin(pass, framebuffer, size), record, contents); });
}

VkRenderingAttachmentInfo GetAttachment(const Image& image)
{
   return {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = image.view, .imageLayout = LAYOUT, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
}

void InRendering(VkCommandBuffer commands, const std::vector<VkRenderingAttachmentInfo>& colors, const Record& record, VkRenderingFlags flags = 0, const VkRect2D& area = {{0, 0}, SIZE})
{
   const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .flags = flags,
      .renderArea = area,
      .layerCount = 1,
      .colorAttachmentCount = uint32_t(colors.size()),
      .pColorAttachments = colors.data()};
   vkCmdBeginRendering(commands, &info);
   record(commands);
   vkCmdEndRendering(commands);
}

void DrawInRendering(const Image& image, VkPipeline pipeline, const Color& color = BRIGHT)
{
   Run([&](VkCommandBuffer commands) { InRendering(commands, {GetAttachment(image)}, [&](VkCommandBuffer inside) { Draw(inside, pipeline, color); }); });
}

// In a render pass or with dynamic rendering, the app's mode tells
void DrawTo(const Image& image, const Color& color = BRIGHT)
{
   if (modern)
   {
      const VkPipeline pipeline = CreatePipeline({.colors = {image.format}});
      DrawInRendering(image, pipeline, color);
      return vkDestroyPipeline(device, pipeline, nullptr);
   }
   const VkRenderPass pass = CreatePass(image.format);
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, {image.view});
   const VkPipeline pipeline = CreatePipeline({.pass = pass});
   InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, pipeline, color); });
   vkDestroyPipeline(device, pipeline, nullptr);
   vkDestroyFramebuffer(device, framebuffer, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
}

VkImageSubresourceLayers GetLayers(const Image& image)
{
   return {GetAspects(image.format), 0, 0, 1};
}

// The copies go through both versions of the commands
void CopyToBuffer(VkCommandBuffer commands, const Image& image)
{
   if (!modern)
   {
      const VkBufferImageCopy region = {.imageSubresource = GetLayers(image), .imageExtent = EXTENT};
      return vkCmdCopyImageToBuffer(commands, image.image, LAYOUT, bytes.buffer, 1, &region);
   }
   const VkBufferImageCopy2 region = {.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2, .imageSubresource = GetLayers(image), .imageExtent = EXTENT};
   const VkCopyImageToBufferInfo2 info = {
      .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2, .srcImage = image.image, .srcImageLayout = LAYOUT, .dstBuffer = bytes.buffer, .regionCount = 1, .pRegions = &region};
   vkCmdCopyImageToBuffer2(commands, &info);
}

void CopyFromBuffer(VkCommandBuffer commands, const Image& image, const VkBufferImageCopy& region)
{
   if (!modern)
      return vkCmdCopyBufferToImage(commands, bytes.buffer, image.image, LAYOUT, 1, &region);
   const VkBufferImageCopy2 region2 = {.sType = VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2,
      .bufferOffset = region.bufferOffset,
      .bufferRowLength = region.bufferRowLength,
      .imageSubresource = region.imageSubresource,
      .imageOffset = region.imageOffset,
      .imageExtent = region.imageExtent};
   const VkCopyBufferToImageInfo2 info = {
      .sType = VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2, .srcBuffer = bytes.buffer, .dstImage = image.image, .dstImageLayout = LAYOUT, .regionCount = 1, .pRegions = &region2};
   vkCmdCopyBufferToImage2(commands, &info);
}

void Copy(const Image& source, const Image& target)
{
   Run([&](VkCommandBuffer commands) {
      if (!modern)
      {
         const VkImageCopy region = {.srcSubresource = GetLayers(source), .dstSubresource = GetLayers(target), .extent = EXTENT};
         return vkCmdCopyImage(commands, source.image, LAYOUT, target.image, LAYOUT, 1, &region);
      }
      const VkImageCopy2 region = {.sType = VK_STRUCTURE_TYPE_IMAGE_COPY_2, .srcSubresource = GetLayers(source), .dstSubresource = GetLayers(target), .extent = EXTENT};
      const VkCopyImageInfo2 info = {.sType = VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2, .srcImage = source.image, .srcImageLayout = LAYOUT, .dstImage = target.image, .dstImageLayout = LAYOUT, .regionCount = 1, .pRegions = &region};
      vkCmdCopyImage2(commands, &info);
   });
}

void Resolve(const Image& source, const Image& target)
{
   Run([&](VkCommandBuffer commands) {
      if (!modern)
      {
         const VkImageResolve region = {.srcSubresource = GetLayers(source), .dstSubresource = GetLayers(target), .extent = EXTENT};
         return vkCmdResolveImage(commands, source.image, LAYOUT, target.image, LAYOUT, 1, &region);
      }
      const VkImageResolve2 region = {.sType = VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2, .srcSubresource = GetLayers(source), .dstSubresource = GetLayers(target), .extent = EXTENT};
      const VkResolveImageInfo2 info = {
         .sType = VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2, .srcImage = source.image, .srcImageLayout = LAYOUT, .dstImage = target.image, .dstImageLayout = LAYOUT, .regionCount = 1, .pRegions = &region};
      vkCmdResolveImage2(commands, &info);
   });
}

void Blit(const Image& source, const Image& target)
{
   const VkOffset3D end = {int32_t(SIZE.width), int32_t(SIZE.height), 1};
   Run([&](VkCommandBuffer commands) {
      if (!modern)
      {
         const VkImageBlit region = {.srcSubresource = GetLayers(source), .srcOffsets = {{}, end}, .dstSubresource = GetLayers(target), .dstOffsets = {{}, end}};
         return vkCmdBlitImage(commands, source.image, LAYOUT, target.image, LAYOUT, 1, &region, VK_FILTER_NEAREST);
      }
      const VkImageBlit2 region = {.sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2, .srcSubresource = GetLayers(source), .srcOffsets = {{}, end}, .dstSubresource = GetLayers(target), .dstOffsets = {{}, end}};
      const VkBlitImageInfo2 info = {.sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2, .srcImage = source.image, .srcImageLayout = LAYOUT, .dstImage = target.image, .dstImageLayout = LAYOUT, .regionCount = 1, .pRegions = &region, .filter = VK_FILTER_NEAREST};
      vkCmdBlitImage2(commands, &info);
   });
}

std::array<uint8_t, 4> GetBytes(size_t texel = 0)
{
   std::array<uint8_t, 4> result;
   memcpy(result.data(), bytes.data + texel * 4, 4);
   return result;
}

void ExpectBytes(const char* name, std::array<uint8_t, 4> wanted, size_t texel = 0)
{
   const std::array<uint8_t, 4> got = GetBytes(texel);
   bool equal = true;
   for (int i = 0; i < 4; i++)
      equal &= std::abs(int(got[i]) - int(wanted[i])) <= 1; // Either side of a half
   char detail[128];
   snprintf(detail, sizeof(detail), "%u %u %u %u, wanted %u %u %u %u", got[0], got[1], got[2], got[3], wanted[0], wanted[1], wanted[2], wanted[3]);
   Expect(name, equal, detail);
}

// What a secondary command buffer knows of dynamic rendering: the formats
const VkCommandBufferInheritanceRenderingInfo RENDERING_INHERITANCE = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
   .colorAttachmentCount = 1,
   .pColorAttachmentFormats = &COLOR,
   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};

// Commands of a secondary command buffer that continues a pass
void ExecuteInPass(VkCommandBuffer commands, const VkCommandBufferInheritanceInfo& inheritance, const Record& record, std::vector<VkCommandBuffer>& made)
{
   const VkCommandBuffer secondary = made.emplace_back(AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY));
   Begin(secondary, &inheritance);
   record(secondary);
   End(secondary);
   vkCmdExecuteCommands(commands, 1, &secondary);
}

void Free(std::vector<VkCommandBuffer>& commands)
{
   vkFreeCommandBuffers(device, pool, uint32_t(commands.size()), commands.data());
   commands.clear();
}

// ---- The cases ----

void TestPasses()
{
   const Image image = CreateImage(COLOR);
   const VkRenderPass pass = CreatePass(COLOR);
   // Ahead of the first framebuffer with an upgraded image, and after it
   const VkPipeline early = CreatePipeline({.pass = pass});
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, {image.view});
   const VkPipeline additive = CreatePipeline({.pass = pass}, {.additive = true});
   InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, early); });
   ExpectColor("a draw in a render pass", image, Bright());
   InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, additive, {{1.f, 1.f, 1.f, 1.f}}); });
   ExpectColor("a blended draw", image, {{Keep(3.5f), Keep(1.5f), Keep(1.25f), 1.f}});

   Clear(image);
   Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, early);
      InPass(commands, GetBegin(pass, framebuffer), [](VkCommandBuffer inside) { Draw(inside, VK_NULL_HANDLE); });
   });
   ExpectColor("a pipeline bound before the render pass", image, Bright());

   // The same pipeline with an image that isn't upgraded, bound once for both
   const Image other = CreateImage(COLOR, TARGET, {.flags = VK_IMAGE_CREATE_ALIAS_BIT});
   const VkFramebuffer other_framebuffer = CreateFramebuffer(pass, {other.view});
   Clear(image);
   Run([&](VkCommandBuffer commands) {
      InPass(commands, GetBegin(pass, framebuffer), [&](VkCommandBuffer inside) { Draw(inside, early); });
      InPass(commands, GetBegin(pass, other_framebuffer), [](VkCommandBuffer inside) { Draw(inside, VK_NULL_HANDLE); });
   });
   ExpectColor("the upgraded image of two with one pipeline", image, Bright());
   ExpectColor("the other one, whose memory is another's too", other, Bright(false));

   Clear(image);
   InPass(pass, framebuffer, ClearAttachment);
   ExpectColor("a clear in a render pass", image, Bright());

   std::vector<VkCommandBuffer> secondaries;
   for (const bool named : {true, false})
   {
      Clear(image);
      const VkCommandBufferInheritanceInfo inheritance = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = pass, .framebuffer = named ? framebuffer : VK_NULL_HANDLE};
      InPass(pass, framebuffer, [&](VkCommandBuffer commands) { ExecuteInPass(commands, inheritance, [&](VkCommandBuffer secondary) { Draw(secondary, early); }, secondaries); }, SIZE, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
      Free(secondaries);
      ExpectColor(named ? "a secondary command buffer" : "a secondary command buffer that doesn't name the framebuffer", image, Bright());
   }

   const VkRenderPass two_subpasses = CreatePass(COLOR, {.subpasses = 2});
   const VkFramebuffer two_framebuffer = CreateFramebuffer(two_subpasses, {image.view});
   const VkPipeline first = CreatePipeline({.pass = two_subpasses});
   const VkPipeline second = CreatePipeline({.pass = two_subpasses, .subpass = 1}, {.additive = true});
   InPass(two_subpasses, two_framebuffer, [&](VkCommandBuffer commands) {
      Draw(commands, first);
      vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
      Draw(commands, second);
   });
   ExpectColor("two subpasses", image, {{Keep(5.f), 1.f, 0.5f, 1.f}});

   for (const VkPipeline pipeline : {early, additive, first, second})
      vkDestroyPipeline(device, pipeline, nullptr);
   for (const VkFramebuffer made : {framebuffer, other_framebuffer, two_framebuffer})
      vkDestroyFramebuffer(device, made, nullptr);
   vkDestroyRenderPass(device, two_subpasses, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
   Destroy(other);
   Destroy(image);
}

void TestDepth()
{
   constexpr float VALUE = 0.1234567f; // 5e-6 off in 16 bits
   const Image color = CreateImage(COLOR);
   const Image depth = CreateImage(DEPTH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER);
   const VkRenderPass pass = CreatePass(COLOR, {.depth = DEPTH});
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, {color.view, depth.view});
   const VkPipeline pipeline = CreatePipeline({.pass = pass, .depth = DEPTH});
   InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, pipeline, BRIGHT, VALUE); });
   ExpectColor("the color of a pass with depth", color, Bright());
   const float drawn = Read(depth).middle.values[0];
   Expect("the depth's precision", (std::abs(drawn - VALUE) < 1e-7f) == upgraded, std::to_string(drawn));

   // What the last pass drew to tells what this one's secondary command buffer is for, by what an attachment is and not by its place
   const VkRenderPass reversed = CreatePass(COLOR, {.depth = DEPTH, .color_last = true});
   const VkFramebuffer reversed_framebuffer = CreateFramebuffer(reversed, {depth.view, color.view});
   InPass(pass, framebuffer, [](VkCommandBuffer) {});
   Clear(color);
   const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = reversed};
   const VkCommandBuffer secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   Begin(secondary, &inheritance);
   Draw(secondary, pipeline, BRIGHT, VALUE);
   End(secondary);
   InPass(reversed, reversed_framebuffer, [&](VkCommandBuffer commands) { vkCmdExecuteCommands(commands, 1, &secondary); }, SIZE, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
   vkFreeCommandBuffers(device, pool, 1, &secondary);
   ExpectColor("a secondary command buffer of a pass with its attachments in another order", color, Bright());
   vkDestroyFramebuffer(device, reversed_framebuffer, nullptr);
   vkDestroyRenderPass(device, reversed, nullptr);
   // The bytes stay as they were where Luma can't convert
   memset(bytes.data, 0xAB, 4);
   Run([&](VkCommandBuffer commands) { CopyToBuffer(commands, depth); });
   uint16_t copied = 0;
   memcpy(&copied, bytes.data, sizeof(copied));
   Expect("a copy of depth to a buffer", copied == (upgraded ? 0xABAB : uint16_t(VALUE * 65535.f + 0.5f)), std::to_string(copied));
   const Image plain = CreateImage(DEPTH, VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER);
   Run([&](VkCommandBuffer commands) {
      const VkBufferImageCopy region = {.imageSubresource = GetLayers(plain), .imageExtent = EXTENT};
      vkCmdFillBuffer(commands, bytes.buffer, 0, VK_WHOLE_SIZE, 0x80008000);
      Barrier(commands);
      CopyFromBuffer(commands, plain, region);
   });
   Blit(depth, plain);
   ExpectColor("a blit of depth", plain, {{upgraded ? 0.5f : VALUE}}, 1e-4f);
   vkDestroyPipeline(device, pipeline, nullptr);
   vkDestroyFramebuffer(device, framebuffer, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
   Destroy(plain);
   Destroy(depth);
   Destroy(color);
}

// An upgraded one keeps its stencil, which the pass and the pipeline need
void TestDepthStencil()
{
   VkFormatProperties properties = {};
   vkGetPhysicalDeviceFormatProperties(physical_device, DEPTH_STENCIL, &properties);
   if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
      return SkipPart("depth with a stencil", on_nvidia);
   constexpr float VALUE = 1.3e-7f; // 1.1e-8 off in 24 bits
   const Image color = CreateImage(COLOR);
   const Image depth = CreateImage(DEPTH_STENCIL, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER);
   const VkRenderPass pass = CreatePass(COLOR, {.depth = DEPTH_STENCIL});
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, {color.view, depth.view});
   const VkPipeline pipeline = CreatePipeline({.pass = pass, .depth = DEPTH_STENCIL});
   InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, pipeline, BRIGHT, VALUE); });
   ExpectColor("the color of a pass with depth and stencil", color, Bright());
   const VkImageViewCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
      .image = depth.image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = DEPTH_STENCIL,
      .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
   Image read = depth;
   Check(vkCreateImageView(device, &info, nullptr, &read.view), "vkCreateImageView");
   const float drawn = Read(read).middle.values[0];
   Expect("the precision of depth with a stencil", (std::abs(drawn - VALUE) < 1e-9f) == upgraded, std::to_string(drawn * 1e7f) + "e-7");
   vkDestroyImageView(device, read.view, nullptr);
   vkDestroyPipeline(device, pipeline, nullptr);
   vkDestroyFramebuffer(device, framebuffer, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
   Destroy(depth);
   Destroy(color);
}

void TestCopies()
{
   const Image image = CreateImage(COLOR);
   Clear(image, BRIGHT);
   ExpectColor("a clear", image, Bright());

   const Image same = CreateImage(COLOR);
   Copy(image, same);
   ExpectColor("a copy between upgraded images", same, Bright());
   Clear(same);
   Blit(image, same);
   ExpectColor("a blit between upgraded images", same, Bright());

   Run([&](VkCommandBuffer commands) { CopyToBuffer(commands, image); });
   ExpectBytes("a copy to a buffer", {255, 128, 64, 255});
   ExpectBytes("its last texel", {255, 128, 64, 255}, SIZE.width * SIZE.height - 1);

   // A part, from a buffer with a longer row: the first texel is that of the region's
   constexpr uint32_t ROW = 32, OFFSET = 64, X = 24, Y = 10;
   for (uint32_t i = 0; i < BUFFER_SIZE; i++)
      bytes.data[i] = std::byte((i - OFFSET) % 251);
   Run([&](VkCommandBuffer commands) {
      CopyFromBuffer(commands, image, {.bufferOffset = OFFSET, .bufferRowLength = ROW, .imageSubresource = GetLayers(image), .imageOffset = {int32_t(X), int32_t(Y), 0}, .imageExtent = {16, 16, 1}});
   });
   const auto texel_bytes = [](uint32_t x, uint32_t y) {
      const uint32_t start = (y * ROW + x) * 4;
      return std::array{uint8_t(start % 251), uint8_t((start + 1) % 251), uint8_t((start + 2) % 251), uint8_t((start + 3) % 251)};
   };
   const auto wanted = texel_bytes(SIZE.width / 2 - X, SIZE.height / 2 - Y);
   const Texels texels = Read(image);
   Expect("a copy of a region from a buffer", IsNear(texels.middle, {{wanted[0] / 255.f, wanted[1] / 255.f, wanted[2] / 255.f, wanted[3] / 255.f}}, 0.001f, 4), std::to_string(texels.middle.values[0] * 255.f));
   Expect("what's outside of the region", IsNear(texels.last, Bright(), 0.003f, 4), std::to_string(texels.last.values[0]));
   Run([&](VkCommandBuffer commands) { CopyToBuffer(commands, image); });
   bool equal = true;
   for (uint32_t y = 0; y < 16; y++)
   {
      for (uint32_t x = 0; x < 16; x++)
         equal &= GetBytes((Y + y) * SIZE.width + X + x) == texel_bytes(x, y);
   }
   Expect("the bytes of a region to an image and back", equal);

   // The device's own memory is full, and there's other memory for the image Luma's copy goes through
   {
      constexpr VkExtent2D PART = {24, 8};
      const Image like = CreateImage(COLOR, TRANSFER, {.size = PART});
      VkMemoryRequirements requirements = {};
      vkGetImageMemoryRequirements(device, like.image, &requirements);
      Destroy(like);
      VkPhysicalDeviceMemoryProperties memory = {};
      vkGetPhysicalDeviceMemoryProperties(physical_device, &memory);
      int own = 0, others = 0;
      for (uint32_t i = 0; i < memory.memoryTypeCount; i++)
      {
         if (requirements.memoryTypeBits & (1u << i))
            (memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT ? own : others)++;
      }
      const HMODULE layer = GetModuleHandleW(L"RefuseLayer.dll");
      if (const auto refuse = layer && others > 0 ? reinterpret_cast<void (*)(int passed, int refused)>(GetProcAddress(layer, "RefuseAllocations")) : nullptr)
      {
         const Image filled = CreateImage(COLOR);
         Clear(filled);
         memset(bytes.data, 0xFF, PART.width * PART.height * 4);
         Run([&](VkCommandBuffer commands) {
            refuse(0, own);
            CopyFromBuffer(commands, filled, {.imageSubresource = GetLayers(filled), .imageOffset = {24, 14, 0}, .imageExtent = {PART.width, PART.height, 1}});
            refuse(0, 0);
         });
         Expect("a copy without the device's own memory", IsNear(Read(filled).middle, {{1.f, 1.f, 1.f, 1.f}}, 0.001f, 4));
         Destroy(filled);
      }
      else if (upgraded)
         printf("  note: a copy without the device's own memory wasn't tried, an image can't have another\n");
   }

   const Image integers = CreateImage(VK_FORMAT_R32_UINT, TRANSFER);
   Clear(image, BRIGHT);
   Copy(image, integers);
   Run([&](VkCommandBuffer commands) { CopyToBuffer(commands, integers); });
   ExpectBytes("a copy to an image that isn't upgraded", {255, 128, 64, 255});
   Clear(image);
   Copy(integers, image);
   ExpectColor("a copy from an image that isn't upgraded", image, Bright(false));

   if (modern)
   {
      // The game waits for its copies alone, and Luma's in their place are others. The synchronization validation tells.
      const Image last = CreateImage(COLOR);
      const auto copy = [](VkCommandBuffer commands, const Image& source, const Image& target) {
         const VkImageCopy region = {.srcSubresource = GetLayers(source), .dstSubresource = GetLayers(target), .extent = EXTENT};
         vkCmdCopyImage(commands, source.image, LAYOUT, target.image, LAYOUT, 1, &region);
      };
      const VkMemoryBarrier2 copied = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
         .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
         .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
         .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
         .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT};
      const VkDependencyInfo dependency = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &copied};
      Run([&](VkCommandBuffer commands) {
         copy(commands, integers, image);
         vkCmdPipelineBarrier2(commands, &dependency);
         copy(commands, image, last);
      });
      ExpectColor("a copy that waits for another", last, Bright(false));
      Destroy(last);
   }

   const Image srgb = CreateImage(SRGB);
   DrawTo(srgb);
   ExpectColor("a draw to an sRGB image", srgb, Bright());
   Run([&](VkCommandBuffer commands) { CopyToBuffer(commands, srgb); });
   ExpectBytes("its encoded bytes", {255, 188, 137, 255});
   Copy(image, srgb);
   ExpectColor("a copy of the bytes to an sRGB image", srgb, {{1.f, 0.2158605f, 0.0512695f, 1.f}});

   if (compute_queue != VK_NULL_HANDLE)
   {
      Run([&](VkCommandBuffer commands) {
         vkCmdFillBuffer(commands, bytes.buffer, 0, VK_WHOLE_SIZE, 0);
         Barrier(commands);
         CopyToBuffer(commands, image);
      },
         true);
      ExpectBytes("a copy on a compute queue", upgraded ? std::array<uint8_t, 4>{} : std::array<uint8_t, 4>{255, 128, 64, 255});
   }
   for (const Image& made : {image, same, integers, srgb})
      Destroy(made);
}

void TestResolves()
{
   const Image multisampled = CreateImage(COLOR, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | TRANSFER, {.samples = samples});
   const Image target = CreateImage(COLOR);
   const Image plain = CreateImage(COLOR, VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER); // Never drawn to: no rule takes it
   const Image refused = CreateImage(COLOR, TARGET, {.flags = VK_IMAGE_CREATE_ALIAS_BIT});
   Clear(multisampled, BRIGHT);
   Resolve(multisampled, target);
   ExpectColor("a resolve", target, Bright());
   Resolve(multisampled, plain);
   ExpectColor("a resolve to an image that isn't upgraded", plain, Bright(false));

   Clear(target);
   Clear(refused);
   const VkRenderPass pass = CreatePass(COLOR, {.resolve = COLOR, .samples = samples});
   const VkPipeline pipeline = CreatePipeline({.pass = pass, .samples = samples});
   const auto resolve_in_pass = [&](const Image& source, const Image& resolved, VkExtent2D area = SIZE) {
      const VkFramebuffer framebuffer = CreateFramebuffer(pass, {source.view, resolved.view});
      InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, pipeline); }, area);
      vkDestroyFramebuffer(device, framebuffer, nullptr);
   };
   // The middle texel is in it, the last one isn't
   constexpr VkExtent2D PART = {40, 24};
   const auto expect_part = [&](const char* name) {
      const Texels texels = Read(refused);
      Expect(name, IsNear(texels.middle, Bright(false), 0.006f, 4) && IsNear(texels.last, GRAY, 0.006f, 4), std::to_string(texels.middle.values[0]) + " and " + std::to_string(texels.last.values[0]));
   };
   resolve_in_pass(multisampled, target);
   ExpectColor("a resolve of a render pass", target, Bright());
   resolve_in_pass(multisampled, refused);
   ExpectColor("one between two formats", refused, Bright(false));
   Clear(refused);
   resolve_in_pass(multisampled, refused, PART);
   expect_part("one of a part of the image");
   const Image refused_source = CreateImage(COLOR, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | TRANSFER, {.samples = samples, .flags = VK_IMAGE_CREATE_ALIAS_BIT});
   Clear(target);
   resolve_in_pass(refused_source, target);
   ExpectColor("one from an image that isn't upgraded", target, Bright(false));
   // Nothing can be copied to it, and Luma can't add the usage
   const Image unwritable = CreateImage(COLOR, TARGET & ~VkImageUsageFlags(VK_IMAGE_USAGE_TRANSFER_DST_BIT), {.flags = VK_IMAGE_CREATE_ALIAS_BIT});
   DrawTo(unwritable, GRAY);
   resolve_in_pass(multisampled, unwritable);
   ExpectColor("one to an image that can't be copied to", unwritable, upgraded ? GRAY : Bright(false));

   // Only a resolve can read more than a sample
   Clear(refused_source);
   Clear(multisampled, BRIGHT);
   Copy(multisampled, refused_source);
   Resolve(refused_source, plain);
   ExpectColor("a copy of a multisampled image to one that isn't upgraded", plain, upgraded ? GRAY : Bright(false));
   if (modern)
   {
      Clear(target);
      Clear(refused);
      const VkPipeline rendering_pipeline = CreatePipeline({.samples = samples});
      const auto resolve_in_rendering = [&](const Image& resolved, VkExtent2D area = SIZE) {
         VkRenderingAttachmentInfo attachment = GetAttachment(multisampled);
         attachment.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
         attachment.resolveImageView = resolved.view;
         attachment.resolveImageLayout = LAYOUT;
         Run([&](VkCommandBuffer commands) { InRendering(commands, {attachment}, [&](VkCommandBuffer inside) { Draw(inside, rendering_pipeline); }, 0, {{0, 0}, area}); });
      };
      resolve_in_rendering(target);
      ExpectColor("a resolve of dynamic rendering", target, Bright());
      resolve_in_rendering(refused);
      ExpectColor("one between two formats with dynamic rendering", refused, Bright(false));
      Clear(refused);
      resolve_in_rendering(refused, PART);
      expect_part("one of a part of the image with dynamic rendering");
      vkDestroyPipeline(device, rendering_pipeline, nullptr);
   }
   vkDestroyPipeline(device, pipeline, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
   for (const Image& made : {multisampled, target, plain, refused, refused_source, unwritable})
      Destroy(made);
}

void Dispatch(VkPipeline pipeline, const Color& color = BRIGHT)
{
   Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      const Push push = {color};
      vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_ALL, 0, sizeof(push), &push);
      vkCmdDispatch(commands, (SIZE.width + 7) / 8, (SIZE.height + 7) / 8, 1);
   });
}

// Read and written by a shader that declares rgba8
void TestStorage()
{
   const Image image = CreateImage(COLOR, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER);
   Clear(image, {{1.f, 0.25f, 0.f, 0.f}});
   BindImage(2, image);
   Dispatch(add_pipeline);
   ExpectColor("a storage image", image, {{Keep(3.5f), 0.75f, 0.25f, 1.f}});
   Destroy(image);

   for (const auto& [name, format] : {std::pair("R8CS", VK_FORMAT_R8_SNORM), std::pair("RG8CS", VK_FORMAT_R8G8_SNORM), std::pair("R16CS", VK_FORMAT_R16_SNORM), std::pair("RG16CS", VK_FORMAT_R16G16_SNORM)})
   {
      const Image signed_image = CreateImage(format, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER);
      BindImage(2, signed_image);
      const auto expect = [&](VkPipeline pipeline, const std::string& what) {
         Dispatch(pipeline);
         const float written = Read(signed_image).middle.values[0];
         Expect(what + name, std::abs(written - Keep(BRIGHT.values[0])) < 0.001f, std::to_string(written));
      };
      expect(CreateCompute(name), "a storage image the shader has as ");
      if (has_maintenance5)
      {
         Clear(signed_image, {});
         const std::vector<char> code = ReadShader(name);
         expect(CreateInlineCompute(GetModuleInfo(code), name), "the same without a module, ");
      }
      Destroy(signed_image);
   }
   if (has_identifiers)
   {
      const std::vector<char> code = ReadShader("R8CS");
      const VkShaderModuleCreateInfo info = GetModuleInfo(code);
      const VkShaderModule module = LoadOwnShader("R8CS");
      VkShaderModuleIdentifierEXT of_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT}, of_module = of_info;
      reinterpret_cast<PFN_vkGetShaderModuleCreateInfoIdentifierEXT>(GetDeviceFunction("vkGetShaderModuleCreateInfoIdentifierEXT"))(device, &info, &of_info);
      reinterpret_cast<PFN_vkGetShaderModuleIdentifierEXT>(GetDeviceFunction("vkGetShaderModuleIdentifierEXT"))(device, module, &of_module);
      vkDestroyShaderModule(device, module, nullptr);
      Expect("a shader's code has the identifier of its module", of_info.identifierSize > 0 && of_info.identifierSize == of_module.identifierSize && memcmp(of_info.identifier, of_module.identifier, of_info.identifierSize) == 0);
   }
   if (has_maintenance5)
   {
      // Drawn with a copy of the pipeline for the target's format: OnUpgradeWarning ends the app when its shader still has the format of the storage image
      const Image written = CreateImage(COLOR, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER), target = CreateImage(COLOR);
      BindImage(2, written);
      const VkPipeline pipeline = CreatePipeline({}, {.pixel = "StorePS", .has_modules = false});
      Run([&](VkCommandBuffer commands) {
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
         InRendering(commands, {GetAttachment(target)}, [&](VkCommandBuffer inside) { Draw(inside, pipeline); });
      });
      ExpectColor("a target of a pixel shader without a module", target, Bright());
      ExpectColor("the storage image it writes", written, Bright());
      vkDestroyPipeline(device, pipeline, nullptr);
      Destroy(written);
      Destroy(target);
   }
   // A rule wants it, and Luma can't take this format out of the shaders: the log says so
   Destroy(CreateImage(VK_FORMAT_R32G32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER));
}

// Of the ways an image can be asked for: only the ones Luma can keep working are upgraded
void TestRequests()
{
   const auto test = [](const char* name, VkFormat format, const ImageOptions& options, bool is_upgraded) {
      const Image image = CreateImage(format, TARGET, options);
      DrawTo(image);
      ExpectColor(name, image, Bright(is_upgraded));
      Destroy(image);
   };
   VkPhysicalDeviceFeatures features = {};
   vkGetPhysicalDeviceFeatures(physical_device, &features);
   if (!modern && features.sparseBinding)
   {
      const VkImageCreateInfo info = GetImageInfo(COLOR, TARGET, {.flags = VK_IMAGE_CREATE_SPARSE_BINDING_BIT});
      VkImage image = VK_NULL_HANDLE;
      Check(vkCreateImage(device, &info, nullptr, &image), "vkCreateImage (sparse)");
      vkDestroyImage(device, image, nullptr);
   }
   if (!modern)
   {
      // The game's own view of it can't be right any more, but nothing breaks
      const Image image = CreateImage(COLOR, TARGET, {.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT});
      vkDestroyImageView(device, CreateOwnView(image.image, SRGB), nullptr);
      DrawTo(image);
      ExpectColor("an image with views of any format", image, Bright());
      return Destroy(image);
   }
   const auto list = [](const std::vector<VkFormat>& formats) {
      return VkImageFormatListCreateInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = uint32_t(formats.size()), .pViewFormats = formats.data()};
   };
   const std::vector<VkFormat> alike = {COLOR, VK_FORMAT_A8B8G8R8_UNORM_PACK32}, srgb = {COLOR, SRGB}, integer = {COLOR, VK_FORMAT_R8G8B8A8_UINT};
   const VkImageFormatListCreateInfo lists[] = {list(alike), list(srgb), list(integer)};
   test("an image with views of formats alike", COLOR, {.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, .chain = &lists[0]}, upgraded);
   test("an image with sRGB views too", COLOR, {.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, .chain = &lists[1]}, false);
   test("an image with integer views too", COLOR, {.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, .chain = &lists[2]}, false);
   // Not one of an image's: as Wolfenstein: Youngblood makes its render targets
   const VkMemoryDedicatedRequirements meaningless = {.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS};
   expected_errors = {"VUID-VkImageCreateInfo-pNext-pNext"};
   test("an image with a structure that isn't for images", COLOR, {.chain = &meaningless}, upgraded);
   expected_errors.clear();
   const VkExternalMemoryImageCreateInfo external = {.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
   const VkExportMemoryAllocateInfo exported = {.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT};
   test("a shared image", COLOR, {.chain = &external, .memory_chain = &exported}, false);
   if (has_host_copies)
   {
      const Image image = CreateImage(COLOR, TARGET | VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT);
      DrawTo(image);
      ExpectColor("an image for host copies", image, Bright(false));
      Destroy(image);
   }
   else
      SkipPart("an image for host copies", on_nvidia);
   if (has_maintenance5)
   {
      const Image image = CreateImage(COLOR);
      Run([&](VkCommandBuffer commands) {
         vkCmdFillBuffer(commands, bytes.buffer, 0, VK_WHOLE_SIZE, 0x40404040);
         Barrier(commands);
         CopyFromBuffer(commands, image, {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, VK_REMAINING_ARRAY_LAYERS}, .imageExtent = EXTENT});
      });
      ExpectColor("a copy to all layers an image has", image, {{0.251f, 0.251f, 0.251f, 0.251f}});
      Destroy(image);
   }
   else
      SkipPart("a copy to all layers an image has", on_nvidia);

   const VkImageCreateInfo info = GetImageInfo(COLOR, TARGET, {});
   const VkDeviceImageMemoryRequirements asked = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &info};
   VkMemoryRequirements2 ahead = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
   vkGetDeviceImageMemoryRequirements(device, &asked, &ahead);
   const Image image = CreateImage(COLOR);
   VkMemoryRequirements created = {};
   vkGetImageMemoryRequirements(device, image.image, &created);
   Destroy(image);
   Expect("the memory requirements asked for ahead", ahead.memoryRequirements.size == created.size && ahead.memoryRequirements.memoryTypeBits == created.memoryTypeBits,
      std::to_string(ahead.memoryRequirements.size) + " and " + std::to_string(created.size));
}

void TestModern()
{
   const Image image = CreateImage(COLOR), plain = CreateImage(PLAIN);
   const VkPipeline pipeline = CreatePipeline({}), both = CreatePipeline({.colors = {COLOR, PLAIN}});
   Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      InRendering(commands, {GetAttachment(image)}, [&](VkCommandBuffer inside) { Draw(inside, VK_NULL_HANDLE); });
   });
   ExpectColor("a pipeline bound before dynamic rendering", image, Bright());
   Clear(image);
   Run([&](VkCommandBuffer commands) { InRendering(commands, {GetAttachment(image), GetAttachment(plain)}, [&](VkCommandBuffer inside) { Draw(inside, both); }); });
   ExpectColor("the upgraded one of two targets", image, Bright());
   ExpectColor("the other target", plain, BRIGHT);

   // Only the formats are there: Luma has to guess, and learns when it was wrong
   const Image refused = CreateImage(COLOR, TARGET, {.flags = VK_IMAGE_CREATE_ALIAS_BIT});
   const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = &RENDERING_INHERITANCE};
   const auto execute = [&](const Image& target) {
      std::vector<VkCommandBuffer> secondaries;
      Run([&](VkCommandBuffer commands) {
         InRendering(commands, {GetAttachment(target)}, [&](VkCommandBuffer inside) { ExecuteInPass(inside, inheritance, [&](VkCommandBuffer secondary) { Draw(secondary, pipeline); }, secondaries); }, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
      });
      Free(secondaries);
   };
   Clear(image);
   execute(image);
   ExpectColor("a secondary command buffer with dynamic rendering", image, Bright());
   Clear(refused);
   execute(refused);
   ExpectColor("one that was guessed wrong", refused, upgraded ? GRAY : Bright(false));
   execute(refused);
   ExpectColor("the next one", refused, Bright(false));

   // Of an extension newer than anything here, which Vulkan has everyone skip
   const VkBaseInStructure unknown = {.sType = VkStructureType(1000999000)};
   expected_errors = {"VUID-VkGraphicsPipelineCreateInfo-pNext-pNext"};
   const VkPipeline uncopied = CreatePipeline({}, {.chain = &unknown});
   expected_errors.clear();
   Clear(image);
   DrawInRendering(image, uncopied);
   ExpectColor("a pipeline with a structure nobody knows", image, Bright());

   const VkRenderPass pass = CreatePass(COLOR, {.second_version = true});
   const VkPipeline pass_pipeline = CreatePipeline({.pass = pass});
   const VkSubpassBeginInfo subpass = {.sType = VK_STRUCTURE_TYPE_SUBPASS_BEGIN_INFO};
   const VkSubpassEndInfo end = {.sType = VK_STRUCTURE_TYPE_SUBPASS_END_INFO};
   // Luma's Development build adds a usage to it, whatever its format
   const VkImageUsageFlags usage = TARGET & ~VkImageUsageFlags(VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
   const Image passed = CreateImage(COLOR, usage);
   const VkFramebuffer imageless = CreateImageless(pass, usage);
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, {passed.view});
   for (const bool has_images : {false, true})
   {
      Clear(passed);
      const VkRenderPassAttachmentBeginInfo views = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO, .attachmentCount = 1, .pAttachments = &passed.view};
      VkRenderPassBeginInfo begin = GetBegin(pass, has_images ? framebuffer : imageless);
      begin.pNext = has_images ? nullptr : &views;
      Run([&](VkCommandBuffer commands) {
         vkCmdBeginRenderPass2(commands, &begin, &subpass);
         Draw(commands, pass_pipeline);
         vkCmdEndRenderPass2(commands, &end);
      });
      ExpectColor(has_images ? "a second version render pass" : "an imageless framebuffer", passed, Bright());
   }

   // Nothing of it is upgraded, but the usage alone gives the pass another framebuffer than the one the secondary command buffer names
   const Image used = CreateImage(PLAIN, usage);
   const VkRenderPass plain_pass = CreatePass(PLAIN);
   const VkPipeline plain_pipeline = CreatePipeline({.pass = plain_pass});
   const VkFramebuffer named = CreateImageless(plain_pass, usage, PLAIN);
   const VkRenderPassAttachmentBeginInfo used_views = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO, .attachmentCount = 1, .pAttachments = &used.view};
   VkRenderPassBeginInfo plain_begin = GetBegin(plain_pass, named);
   plain_begin.pNext = &used_views;
   const VkCommandBufferInheritanceInfo naming = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = plain_pass, .framebuffer = named};
   std::vector<VkCommandBuffer> secondaries;
   Run([&](VkCommandBuffer commands) {
      InPass(commands, plain_begin, [&](VkCommandBuffer inside) { ExecuteInPass(inside, naming, [&](VkCommandBuffer secondary) { Draw(secondary, plain_pipeline); }, secondaries); }, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
   });
   Free(secondaries);
   ExpectColor("a secondary command buffer that names an imageless framebuffer", used, BRIGHT);
   vkDestroyPipeline(device, plain_pipeline, nullptr);
   vkDestroyFramebuffer(device, named, nullptr);
   vkDestroyRenderPass(device, plain_pass, nullptr);
   Destroy(used);

   for (const VkPipeline made : {pipeline, both, uncopied, pass_pipeline})
      vkDestroyPipeline(device, made, nullptr);
   vkDestroyFramebuffer(device, imageless, nullptr);
   vkDestroyFramebuffer(device, framebuffer, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
   for (const Image& made : {image, plain, refused, passed})
      Destroy(made);
}

// Two secondary command buffers recorded ahead of their passes, for an upgraded image and for another. Neither names its image: Luma takes the
// last pass each ran in for the next one, so only the first time one can be wrong.
void TestSecondaries()
{
   const Image image = CreateImage(COLOR), refused = CreateImage(COLOR, TARGET, {.flags = VK_IMAGE_CREATE_ALIAS_BIT});
   const Image* const targets[] = {&image, &refused};
   const VkRenderPass pass = modern ? VkRenderPass(VK_NULL_HANDLE) : CreatePass(COLOR);
   const VkPipeline pipeline = CreatePipeline({.pass = pass});
   VkFramebuffer framebuffers[2] = {};
   for (size_t i = 0; i < 2 && !modern; i++)
      framebuffers[i] = CreateFramebuffer(pass, {targets[i]->view});
   const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = modern ? &RENDERING_INHERITANCE : nullptr, .renderPass = pass};
   const auto run = [&](size_t target, const VkCommandBuffer& secondary) {
      const auto execute = [&](VkCommandBuffer commands) { vkCmdExecuteCommands(commands, 1, &secondary); };
      if (modern)
         return Run([&](VkCommandBuffer commands) { InRendering(commands, {GetAttachment(*targets[target])}, execute, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT); });
      InPass(pass, framebuffers[target], execute, SIZE, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
   };
   const VkCommandBuffer secondaries[] = {AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY), AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY)};
   for (int round = 0; round < 3; round++)
   {
      Clear(image);
      Clear(refused);
      for (const VkCommandBuffer secondary : secondaries)
      {
         Begin(secondary, &inheritance);
         Draw(secondary, pipeline);
         End(secondary);
      }
      run(0, secondaries[0]);
      run(1, secondaries[1]);
      if (round == 0)
         continue;
      ExpectColor("a secondary command buffer recorded again", image, Bright());
      ExpectColor("the one of an image that isn't upgraded", refused, Bright(false));
   }

   // One Luma guesses wrong that isn't recorded again: it can't run any time, which UpgradeCheck.py finds in the log and the counters
   if (!modern)
      InPass(pass, framebuffers[0], [](VkCommandBuffer) {});
   const VkCommandBuffer reused = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   const VkCommandBufferBeginInfo reusable = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, .pInheritanceInfo = &inheritance};
   for (const bool again : {false, true})
   {
      Check(vkBeginCommandBuffer(reused, &reusable), "vkBeginCommandBuffer");
      Draw(reused, pipeline);
      End(reused);
      Clear(refused);
      run(1, reused);
      run(1, reused);
      ExpectColor(again ? "the reused one recorded again" : "a secondary command buffer that runs twice as it is", refused, upgraded && !again ? GRAY : Bright(false));
   }
   vkFreeCommandBuffers(device, pool, 1, &reused);

   vkFreeCommandBuffers(device, pool, 2, secondaries);
   for (const VkFramebuffer framebuffer : framebuffers)
      vkDestroyFramebuffer(device, framebuffer, nullptr);
   vkDestroyPipeline(device, pipeline, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
   Destroy(refused);
   Destroy(image);
}

// A driver without memory for the passes and framebuffers Luma needs for upgraded images. The game's own don't fit them: no such framebuffer may
// be made, and no command buffer with such a pass may run. The next try works.
void TestRefusals()
{
   using RefuseFunction = void (*)(int pass, int framebuffer);
   const auto refuse = reinterpret_cast<RefuseFunction>(GetProcAddress(GetModuleHandleW(L"RefuseLayer.dll"), "Refuse"));
   if (!refuse)
      Fail("RefuseLayer.dll", GetLastError());
   const auto expect_refused = [&](const char* name, VkResult result) {
      refuse(0, 0);
      Expect(name, result == VK_ERROR_OUT_OF_HOST_MEMORY, "result " + std::to_string(result));
   };
   // Shapes no other test has: neither twin is there. The first pass Luma makes is the twin, the second the one its pipelines are made for.
   const Image image = CreateImage(COLOR, TARGET, {.samples = samples}), single = CreateImage(COLOR);
   const VkRenderPass pass = CreatePass(COLOR, {.samples = samples, .subpasses = 2});
   for (const int refused : {1, 2})
   {
      const VkFramebufferCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = pass, .attachmentCount = 1, .pAttachments = &image.view, .width = SIZE.width, .height = SIZE.height, .layers = 1};
      VkFramebuffer framebuffer = VK_NULL_HANDLE;
      refuse(refused, 0);
      expect_refused(refused == 1 ? "a framebuffer whose pass is refused" : "one whose pipelines' pass is refused", vkCreateFramebuffer(device, &info, nullptr, &framebuffer));
   }
   vkDestroyFramebuffer(device, CreateFramebuffer(pass, {image.view}), nullptr);

   // Only the end of the command buffer can tell. It's submitted all the same: nothing of it may run, its clear neither.
   const auto record = [&](const VkRenderPassBeginInfo& begin) {
      Clear(single);
      const VkCommandBuffer commands = AllocateCommands(pool);
      Begin(commands);
      const VkClearColorValue color = {{1.f, 1.f, 1.f, 1.f}};
      vkCmdClearColorImage(commands, single.image, LAYOUT, &color, 1, &COLOR_RANGE);
      Barrier(commands);
      expected_errors = {"VUID-VkRenderPassBeginInfo-renderPass-00904"}; // The game's pass doesn't fit
      InPass(commands, begin, [](VkCommandBuffer) {});
      const VkResult result = vkEndCommandBuffer(commands);
      expected_errors.clear();
      Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
      Check(vkQueueWaitIdle(queue), "vkQueueWaitIdle");
      ExpectColor("a refused command buffer that's submitted", single, GRAY);
      vkFreeCommandBuffers(device, pool, 1, &commands);
      return result;
   };
   const VkRenderPass made = CreatePass(COLOR), begun = CreatePass(COLOR, {.load = VK_ATTACHMENT_LOAD_OP_DONT_CARE});
   const VkPipeline pipeline = CreatePipeline({.pass = begun});
   const VkFramebuffer framebuffer = CreateFramebuffer(made, {single.view});
   // A secondary one says it at its start
   const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = begun, .framebuffer = framebuffer};
   const VkCommandBufferBeginInfo secondary_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT, .pInheritanceInfo = &inheritance};
   const VkCommandBuffer secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   refuse(1, 0);
   expect_refused("a secondary command buffer whose pass is refused", vkBeginCommandBuffer(secondary, &secondary_info));
   refuse(1, 0);
   expect_refused("a command buffer with a refused pass", record(GetBegin(begun, framebuffer)));
   // The secondary one, run all the same: the pass goes without it (UpgradeCheck.py counts it)
   InPass(begun, framebuffer, [&](VkCommandBuffer commands) { vkCmdExecuteCommands(commands, 1, &secondary); }, SIZE, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
   vkFreeCommandBuffers(device, pool, 1, &secondary);
   InPass(begun, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, pipeline); });
   ExpectColor("the pass once it isn't refused", single, Bright());
   vkDestroyFramebuffer(device, framebuffer, nullptr);

   if (modern)
   {
      const VkFramebuffer imageless = CreateImageless(begun, TARGET);
      const VkRenderPassAttachmentBeginInfo views = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO, .attachmentCount = 1, .pAttachments = &single.view};
      VkRenderPassBeginInfo begin = GetBegin(begun, imageless);
      begin.pNext = &views;
      refuse(0, 1);
      expect_refused("a command buffer with a refused framebuffer", record(begin));
      Clear(single);
      Run([&](VkCommandBuffer commands) { InPass(commands, begin, [&](VkCommandBuffer inside) { Draw(inside, pipeline); }); });
      ExpectColor("the framebuffer once it isn't refused", single, Bright());
      vkDestroyFramebuffer(device, imageless, nullptr);
   }
   // Neither the pipeline for the upgraded image nor one that draws nothing, when it's made and when it's bound: the game's own is for its format
   const auto refuse_pipelines = reinterpret_cast<void (*)(int call, int more)>(GetProcAddress(GetModuleHandleW(L"RefuseLayer.dll"), "RefusePipelines"));
   if (!refuse_pipelines)
      Fail("RefuseLayer.dll", GetLastError());
   const VkFramebuffer whole = CreateFramebuffer(begun, {single.view});
   refuse_pipelines(2, 1000);
   const VkPipeline lost = CreatePipeline({.pass = begun});
   Clear(single);
   const VkCommandBuffer commands = AllocateCommands(pool);
   Begin(commands);
   InPass(commands, GetBegin(begun, whole), [&](VkCommandBuffer inside) { Draw(inside, lost); });
   expect_refused("a command buffer with a refused pipeline", vkEndCommandBuffer(commands));
   refuse_pipelines(0, 0);
   Submit(queue, commands, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);
   Check(vkQueueWaitIdle(queue), "vkQueueWaitIdle");
   ExpectColor("it's submitted", single, GRAY);
   vkFreeCommandBuffers(device, pool, 1, &commands);
   InPass(begun, whole, [&](VkCommandBuffer inside) { Draw(inside, lost); });
   ExpectColor("the pipeline once it isn't refused", single, Bright());
   vkDestroyPipeline(device, lost, nullptr);
   vkDestroyFramebuffer(device, whole, nullptr);

   vkDestroyPipeline(device, pipeline, nullptr);
   for (const VkRenderPass created : {pass, made, begun})
      vkDestroyRenderPass(device, created, nullptr);
   Destroy(single);
   Destroy(image);
}

void TestLibraries()
{
   const Image image = CreateImage(COLOR), second = CreateImage(COLOR);
   // Formats seen before: the twin is made with the pipeline
   for (const Linking linking : {Linking::Libraries, Linking::OwnOutput})
   {
      const VkPipeline pipeline = CreatePipeline({}, {.additive = true, .linking = linking});
      Clear(image);
      DrawInRendering(image, pipeline);
      ExpectColor(linking == Linking::Libraries ? "a pipeline linked from libraries" : "one linked with its own output", image, {{Keep(2.75f), 0.75f, 0.5f, 1.f}});
      vkDestroyPipeline(device, pipeline, nullptr);
   }
   // Formats not seen before: made when it's bound, after the game destroyed the libraries
   const VkPipeline both = CreatePipeline({.colors = {COLOR, COLOR}}, {.linking = Linking::Libraries});
   Clear(image);
   Clear(second);
   Run([&](VkCommandBuffer commands) { InRendering(commands, {GetAttachment(image), GetAttachment(second)}, [&](VkCommandBuffer inside) { Draw(inside, both); }); });
   ExpectColor("one with destroyed libraries", image, Bright());
   ExpectColor("its second target", second, Bright());
   vkDestroyPipeline(device, both, nullptr);

   const VkRenderPass pass = CreatePass(COLOR);
   const VkFramebuffer framebuffer = CreateFramebuffer(pass, {image.view});
   const VkPipeline passed = CreatePipeline({.pass = pass}, {.linking = Linking::Libraries});
   Clear(image);
   InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, passed); });
   ExpectColor("one for a render pass", image, Bright());
   vkDestroyPipeline(device, passed, nullptr);
   vkDestroyFramebuffer(device, framebuffer, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
   Destroy(second);
   Destroy(image);
}

// ---- The swapchain ----

struct Swapchain
{
   VkSwapchainKHR handle = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkExtent2D size = {};
   std::vector<Image> images;
   VkRenderPass pass = VK_NULL_HANDLE;
   std::vector<VkFramebuffer> framebuffers;
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkSemaphore acquired = VK_NULL_HANDLE;
};

Swapchain CreateSwapchain(VkFormat format, VkSwapchainKHR old = VK_NULL_HANDLE, const VkImageFormatListCreateInfo* views = nullptr)
{
   RECT client = {};
   GetClientRect(window, &client);
   Swapchain swapchain = {.format = format, .size = {uint32_t(client.right), uint32_t(client.bottom)}};
   VkSwapchainCreateInfoKHR info = GetSwapchainInfo(surface, swapchain.size.width, swapchain.size.height, format);
   info.pNext = views;
   info.flags = views ? VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR : 0u;
   info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | (blits_to_swapchain ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0u);
   info.oldSwapchain = old;
   swapchain.handle = ::CreateSwapchain(info);
   swapchain.pass = CreatePass(format);
   // UpgradeCheck.py replaces its pixel shader, which only the libraries have
   swapchain.pipeline = CreatePipeline({.pass = swapchain.pass}, {.linking = has_libraries ? Linking::Libraries : Linking::None});
   for (const VkImage handle : GetSwapchainImages(swapchain.handle))
   {
      const Image& image = swapchain.images.emplace_back(handle, CreateOwnView(handle, format), VkDeviceMemory(VK_NULL_HANDLE), format);
      swapchain.framebuffers.push_back(CreateFramebuffer(swapchain.pass, {image.view}, swapchain.size));
   }
   swapchain.acquired = CreateSemaphoreObject();
   return swapchain;
}

void Destroy(const Swapchain& swapchain)
{
   Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
   for (size_t i = 0; i < swapchain.images.size(); i++)
   {
      vkDestroyFramebuffer(device, swapchain.framebuffers[i], nullptr);
      vkDestroyImageView(device, swapchain.images[i].view, nullptr);
   }
   vkDestroyPipeline(device, swapchain.pipeline, nullptr);
   vkDestroyRenderPass(device, swapchain.pass, nullptr);
   vkDestroySwapchainKHR(device, swapchain.handle, nullptr);
}

// In another size or format
void Recreate(Swapchain& swapchain, VkExtent2D size, VkFormat format, const VkImageFormatListCreateInfo* views = nullptr)
{
   SetWindowPos(window, nullptr, 0, 0, size.width, size.height, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
   PumpMessages();
   const Swapchain next = CreateSwapchain(format, swapchain.handle, views);
   Destroy(swapchain);
   swapchain = next;
}

// The frame is done when it's presented: nothing is in flight. `finish`: draws over the image in LAYOUT.
void Present(const Swapchain& swapchain, const Color& color, const char* name = nullptr, bool is_upgraded = false, const std::function<void(const Image& image)>& finish = {})
{
   uint32_t index = 0;
   Check(vkAcquireNextImageKHR(device, swapchain.handle, UINT64_MAX, swapchain.acquired, VK_NULL_HANDLE, &index), "vkAcquireNextImageKHR");
   const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
   const VkSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &swapchain.acquired, .pWaitDstStageMask = &stage};
   Check(vkQueueSubmit(queue, 1, &wait, VK_NULL_HANDLE), "vkQueueSubmit");
   const Image& image = swapchain.images[index];
   Run([&](VkCommandBuffer commands) { Transition(commands, image.image, VK_IMAGE_LAYOUT_UNDEFINED, LAYOUT); });
   InPass(swapchain.pass, swapchain.framebuffers[index], [&](VkCommandBuffer commands) { Draw(commands, swapchain.pipeline, color); }, swapchain.size);
   if (name)
   {
      ExpectColor(name, image, {{Keep(color.values[0], is_upgraded), color.values[1], color.values[2], color.values[3]}});
      // Resolved from a target of the same size and format, which is upgraded with it
      const Image multisampled = CreateImage(swapchain.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, {.size = swapchain.size, .samples = samples});
      const VkRenderPass pass = CreatePass(swapchain.format, {.resolve = swapchain.format, .samples = samples});
      const VkFramebuffer framebuffer = CreateFramebuffer(pass, {multisampled.view, image.view}, swapchain.size);
      const VkPipeline pipeline = CreatePipeline({.pass = pass, .samples = samples});
      InPass(pass, framebuffer, [&](VkCommandBuffer commands) { Draw(commands, pipeline, {{3.f, 0.f, 0.f, 1.f}}); }, swapchain.size);
      ExpectColor((std::string(name) + ", resolved to"), image, {{Keep(3.f, is_upgraded), 0.f, 0.f, 1.f}});
      vkDestroyPipeline(device, pipeline, nullptr);
      vkDestroyFramebuffer(device, framebuffer, nullptr);
      vkDestroyRenderPass(device, pass, nullptr);
      Destroy(multisampled);
   }
   if (finish)
      finish(image);
   Run([&](VkCommandBuffer commands) { Transition(commands, image.image, LAYOUT, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR); });
   const VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .swapchainCount = 1, .pSwapchains = &swapchain.handle, .pImageIndices = &index};
   Check(vkQueuePresentKHR(queue, &present), "vkQueuePresentKHR");
}

// The game gets its own swapchain, in place of the old one, when Luma's can't be made or can't be drawn to
void TestSwapchainRefusals(Swapchain& swapchain)
{
   const HMODULE layer = GetModuleHandleW(L"RefuseLayer.dll");
   const auto refuse = reinterpret_cast<void (*)(int pass, int framebuffer)>(GetProcAddress(layer, "Refuse"));
   const auto refuse_swapchain = reinterpret_cast<void (*)(bool by_driver)>(GetProcAddress(layer, "RefuseSwapchain"));
   if (!refuse || !refuse_swapchain)
      Fail("RefuseLayer.dll", GetLastError());
   const auto recreate = [&](const char* name = nullptr) {
      Recreate(swapchain, WINDOW, VK_FORMAT_B8G8R8A8_UNORM);
      Present(swapchain, BRIGHT, name);
   };
   refuse(1, 0); // Composition's
   recreate("the game's own swapchain");
   refuse(0, 0);
   recreate();
   refuse_swapchain(true);
   recreate();
   recreate();
   // The validation layer takes the old swapchain for retired, the driver doesn't
   expected_errors = {"VUID-VkSwapchainCreateInfoKHR-oldSwapchain-01933"};
   refuse_swapchain(false);
   recreate();
   expected_errors.clear();
}

// UpgradeCheck.py names ColorPS for its first target, TwoPS for the second and AddCS for its storage image, and no format. An image is upgraded when the game makes it again
// after one of them drew to one like it, and in the next start right away.
void TestSeeds(bool again, Swapchain& swapchain, HMODULE vulkan)
{
   const GraphicsPipelineState state(layout, VK_NULL_HANDLE, GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("FillVS"), "FillVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("ColorPS"), "ColorPS"));
   const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &COLOR};
   VkGraphicsPipelineCreateInfo twice = state.info;
   twice.pNext = &rendering;
   // A game's module hasn't it
   const auto forgets = reinterpret_cast<bool (*)(VkDevice, const VkGraphicsPipelineCreateInfo*)>(GetProcAddress(vulkan, "LumaSeedsForget"));
   if (forgets)
      Expect("two pipelines with one handle are forgotten once both are destroyed", forgets(device, &twice));

   const auto test = [&](const char* name, VkFormat format, VkImageUsageFlags usage, bool first, bool second) {
      for (const bool made_again : {false, true})
      {
         const Image image = CreateImage(format, usage);
         DrawTo(image);
         ExpectColor(std::string(name) + (made_again ? ", made again" : ""), image, Bright(made_again ? second : first));
         Destroy(image);
      }
   };
   // The game asks for the memory of such an image ahead of it, and learns of the upgrade only when it asks again
   const VkImageCreateInfo target_info = GetImageInfo(COLOR, TARGET, {});
   const auto get_told_size = [&] {
      const VkDeviceImageMemoryRequirements asked = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &target_info};
      VkMemoryRequirements2 told = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
      vkGetDeviceImageMemoryRequirements(device, &asked, &told);
      return told.memoryRequirements.size;
   };
   VkDeviceSize told_size = get_told_size();
   const auto test_told = [&](const std::string& name, bool is_upgraded) {
      const Image image = CreateImage(COLOR);
      VkMemoryRequirements needed = {};
      vkGetImageMemoryRequirements(device, image.image, &needed);
      Expect(name + " fits into the memory the game was told of", needed.size <= told_size, std::to_string(needed.size) + " of " + std::to_string(told_size) + " bytes");
      DrawTo(image);
      ExpectColor(name, image, Bright(is_upgraded));
      Destroy(image);
   };
   test_told("the target of a shader", again);
   test_told("the target of a shader, made again", again);
   told_size = get_told_size();
   test_told("the target of a shader, made again after the game asked", true);
   test("one with another usage", COLOR, TARGET | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT, again, true);
   // The shaders that write it are made for the formats known at the start
   test("one that's a storage image too", VK_FORMAT_R16G16B16A16_UNORM, TARGET | VK_IMAGE_USAGE_STORAGE_BIT, again, again);
   test("one in a format that can't be upgraded", PLAIN, TARGET, true, true);

   // The shaders are made for this format from the start, the swapchain's upgrade needs it
   for (const bool made_again : {false, true})
   {
      const Image image = CreateImage(COLOR, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER);
      Clear(image, {{1.f, 0.25f, 0.f, 0.f}});
      BindImage(2, image);
      Dispatch(add_pipeline);
      ExpectColor(made_again ? "what a compute shader writes, made again" : "what a compute shader writes", image, {{Keep(3.5f, again || made_again), 0.75f, 0.25f, 1.f}});
      Destroy(image);
   }

   // Of two targets only one is named. The third image is in a pass a named shader's pipeline is still bound in, and draws nothing.
   constexpr VkImageCreateFlags MUTABLE = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   const VkPipeline both = CreatePipeline({.colors = {COLOR, COLOR}}), single = CreatePipeline({});
   for (const bool made_again : {false, true})
   {
      const Image other = CreateImage(COLOR, TARGET | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT, {.flags = MUTABLE | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT});
      const Image named = CreateImage(COLOR, TARGET, {.flags = MUTABLE});
      const Image cleared = CreateImage(COLOR, TARGET | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT, {.flags = MUTABLE});
      const Image known = CreateImage(COLOR);
      Run([&](VkCommandBuffer commands) {
         InRendering(commands, {GetAttachment(other), GetAttachment(named)}, [&](VkCommandBuffer inside) { Draw(inside, both); });
         InRendering(commands, {GetAttachment(known)}, [&](VkCommandBuffer inside) { Draw(inside, single); });
         Barrier(commands);
         InRendering(commands, {GetAttachment(cleared)}, ClearAttachment);
      });
      ExpectColor("the target that isn't named", other, Bright(false));
      ExpectColor("the one that is", named, Bright(again || made_again));
      ExpectColor("a target only cleared", cleared, Bright(false));
      for (const Image& image : {other, named, cleared, known})
         Destroy(image);
   }

   // Half of the swapchain, before and after that changes. In a render pass, with the pipeline bound ahead of it.
   const VkRenderPass pass = CreatePass(COLOR);
   const VkPipeline passed = CreatePipeline({.pass = pass});
   for (const bool resized : {false, true})
   {
      const VkExtent2D size = {swapchain.size.width / 2, swapchain.size.height / 2};
      const Image image = CreateImage(COLOR, TARGET, {.size = size});
      const VkFramebuffer framebuffer = CreateFramebuffer(pass, {image.view}, size);
      Run([&](VkCommandBuffer commands) {
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, passed);
         InPass(commands, GetBegin(pass, framebuffer, size), [](VkCommandBuffer inside) { Draw(inside, VK_NULL_HANDLE); });
      });
      ExpectColor(resized ? "it in the new size" : "one that follows the swapchain's size", image, Bright(again || resized));
      vkDestroyFramebuffer(device, framebuffer, nullptr);
      Destroy(image);
      if (!resized)
         Recreate(swapchain, {WINDOW.width / 2, WINDOW.height / 2}, swapchain.format);
   }
   for (const VkPipeline pipeline : {both, single, passed})
      vkDestroyPipeline(device, pipeline, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
}

// CopyCS with its descriptors in a buffer: Luma can only read them once the commands are submitted
class CopyFromMemory
{
public:
   CopyFromMemory()
   {
      VkPhysicalDeviceProperties2 properties2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &properties};
      reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"))(physical_device, &properties2);
      const VkDescriptorSetLayoutBinding bindings[] = {
         {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
      memory_set = CreateSetLayout(bindings, VK_DESCRIPTOR_SET_LAYOUT_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
      memory_layout = CreatePipelineLayout({&memory_set, 1}, {VK_SHADER_STAGE_ALL, 0, sizeof(Push)});
      pipeline = CreateComputePipeline(memory_layout, LoadShader("CopyCS"), "CopyCS", nullptr, VK_PIPELINE_CREATE_DESCRIPTOR_BUFFER_BIT_EXT);
      buffer = CreateBuffer(BUFFER_SIZE, VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
      const VkBufferDeviceAddressInfo address_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer.buffer};
      buffer.address = vkGetBufferDeviceAddress(device, &address_info);
   }

   // Finished when it returns
   void Copy(const Image& source, const Image& target, bool in_secondary)
   {
      Write(0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, source, properties.sampledImageDescriptorSize);
      Write(2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, target, properties.storageImageDescriptorSize);
      const auto dispatch = [&](VkCommandBuffer commands) {
         const VkDescriptorBufferBindingInfoEXT binding = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT, .address = buffer.address, .usage = VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT};
         const uint32_t index = 0;
         const VkDeviceSize offset = 0;
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
         vkCmdBindDescriptorBuffersEXT(commands, 1, &binding);
         vkCmdSetDescriptorBufferOffsetsEXT(commands, VK_PIPELINE_BIND_POINT_COMPUTE, memory_layout, 0, 1, &index, &offset);
         vkCmdDispatch(commands, (SIZE.width + 7) / 8, (SIZE.height + 7) / 8, 1);
      };
      if (!in_secondary)
         return Run(dispatch);
      const VkCommandBuffer secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
      Begin(secondary, &inheritance, false);
      dispatch(secondary);
      End(secondary);
      Run([&](VkCommandBuffer commands) { vkCmdExecuteCommands(commands, 1, &secondary); });
      vkFreeCommandBuffers(device, pool, 1, &secondary);
   }

private:
   void Write(uint32_t binding, VkDescriptorType type, const Image& image, size_t size)
   {
      const VkDescriptorImageInfo described = {VK_NULL_HANDLE, image.view, LAYOUT};
      const VkDescriptorGetInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = type, .data = {.pSampledImage = &described}}; // Both types' are the same
      VkDeviceSize offset = 0;
      vkGetDescriptorSetLayoutBindingOffsetEXT(device, memory_set, binding, &offset);
      vkGetDescriptorEXT(device, &info, size, buffer.data + offset);
   }

   VkPhysicalDeviceDescriptorBufferPropertiesEXT properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT};
   VkDescriptorSetLayout memory_set = VK_NULL_HANDLE;
   VkPipelineLayout memory_layout = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
   Buffer buffer;
};

// What the frames after TestChains go on with, for the trace: a draw that reads one of the images and draws to another
struct ChainFrame
{
   std::vector<Image> images;
   VkPipeline pipeline = VK_NULL_HANDLE;
   Image target;
};

// ColorPS is named, so what it draws to is upgraded, and from there it goes on: to what that is copied to, and what shaders make of it. Each
// step is learned when the one before it is upgraded, a round later. `state` is what an earlier start left: nothing ("first"), all ("again"),
// all but only copies go on now ("direct"), or only what ColorPS draws to, the rules having changed ("dropped").
// `trace`: null without the module of VulkanDrawTest.
ChainFrame TestChains(std::string_view state, Swapchain& swapchain, TraceFunction trace)
{
   constexpr VkImageUsageFlags SAMPLED = VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER;
   constexpr VkImageCreateFlags MUTABLE = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   const bool known = state == "again" || state == "direct";
   const VkPipeline sample = CreatePipeline({}, {.pixel = "SamplePS"}), multisampled = CreatePipeline({.samples = samples});
   const VkPipeline copy = CreateCompute("CopyCS");
   CopyFromMemory copy_from_memory;
   const VkExtent2D narrow = {SIZE.width / 2, SIZE.height};
   std::vector<Image> images;
   for (int round = 0; round < 4; round++)
   {
      for (const Image& image : std::exchange(images, {}))
         Destroy(image);
      const auto make = [&](VkImageUsageFlags usage, const ImageOptions& options = {}) { return images.emplace_back(CreateImage(COLOR, usage, options)); };
      // The `step` of the chain
      const auto expect = [&](const char* name, const Image& image, int step, bool goes_on = true) {
         ExpectColor(std::string(name) + ", round " + std::to_string(round), image, Bright(goes_on && (known || round + (state == "dropped") >= step)));
      };
      const Image source = make(TARGET);
      DrawTo(source);
      expect("the shader's target", source, 1);
      const Image copied = make(SAMPLED);
      Copy(source, copied);
      expect("a copy of it", copied, 2);
      const Image next = make(SAMPLED, {.flags = MUTABLE});
      Copy(copied, next);
      expect("a copy of that", next, 3);
      const Image blitted = make(TARGET | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
      Blit(source, blitted);
      expect("a blit of it", blitted, 2);
      const Image other_shape = make(TARGET | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT, {.size = narrow});
      Run([&](VkCommandBuffer commands) {
         const VkImageBlit region = {.srcSubresource = GetLayers(source),
            .srcOffsets = {{}, {int32_t(SIZE.width), int32_t(SIZE.height), 1}},
            .dstSubresource = GetLayers(other_shape),
            .dstOffsets = {{}, {int32_t(narrow.width), int32_t(narrow.height), 1}}};
         vkCmdBlitImage(commands, source.image, LAYOUT, other_shape.image, LAYOUT, 1, &region, VK_FILTER_NEAREST);
      });
      expect("a blit to another shape", other_shape, 0, false);

      const Image multisampled_source = make(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | TRANSFER, {.samples = samples});
      DrawInRendering(multisampled_source, multisampled);
      const Image resolved = make(SAMPLED, {.flags = MUTABLE | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT});
      Resolve(multisampled_source, resolved);
      expect("a resolve", resolved, 2);

      const bool draws = state != "direct";
      const Image drawn = make(TARGET, {.flags = MUTABLE}), cleared = make(TARGET, {.flags = MUTABLE | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT});
      BindImage(0, source);
      Run([&](VkCommandBuffer commands) {
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
         // The same draw to two targets: the first is known from its blit already
         InRendering(commands, {GetAttachment(blitted)}, [&](VkCommandBuffer inside) { Draw(inside, sample); });
         InRendering(commands, {GetAttachment(drawn)}, [&](VkCommandBuffer inside) { Draw(inside, VK_NULL_HANDLE); });
         InRendering(commands, {GetAttachment(cleared)}, ClearAttachment);
      });
      expect("a target of a draw that reads it", drawn, 2, draws);
      expect("a target of no draw", cleared, 0, false);

      const Image written = make(SAMPLED | VK_IMAGE_USAGE_STORAGE_BIT);
      BindImage(0, source);
      BindImage(2, written);
      Dispatch(copy);
      expect("what a dispatch that reads it writes", written, 2, draws);
      // In the set of a dispatch whose shader doesn't have it
      const Image unwritten = make(SAMPLED | VK_IMAGE_USAGE_STORAGE_BIT, {.flags = MUTABLE});
      Clear(unwritten, BRIGHT);
      BindImage(2, unwritten);
      expect("the shader's target, once more", source, 1);
      expect("a storage image the shader doesn't write", unwritten, 0, false);
      BindImage(2, written);

      // They're learned at the submit, in the round after the source's: once each
      TracedFrame traced;
      const bool is_traced = trace && round > 0 && StartTrace(trace, [&] { Present(swapchain, BRIGHT); }, traced);
      for (const bool in_secondary : {false, true})
      {
         const Image target = make(SAMPLED | VK_IMAGE_USAGE_STORAGE_BIT | (in_secondary ? VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT : 0), {.flags = in_secondary ? 0 : MUTABLE | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT});
         copy_from_memory.Copy(source, target, in_secondary);
         expect(in_secondary ? "what one in a secondary command buffer writes, its descriptors in memory" : "what one with descriptors in memory writes", target, 2, draws);
      }
      if (is_traced)
      {
         Present(swapchain, BRIGHT);
         trace(false, &traced);
         Expect("the trace's calls with descriptors in memory that taught Luma, round " + std::to_string(round), traced.seeds == 0 && traced.propagated == (round == 1 ? 2u : 0u), std::to_string(traced.seeds) + " seeds, " + std::to_string(traced.propagated) + " chained");
      }
   }
   vkDestroyPipeline(device, multisampled, nullptr);
   BindImage(0, images[0]);
   return {images, sample, images[7]};
}

// ---- Resources::Scaling, with the module of VulkanDrawTest (Main.cpp) ----

struct ScalingModule
{
   void (*set)(bool active, uint32_t width, uint32_t height) = nullptr; // The window, on the calling thread
   void (*enable)(bool enabled) = nullptr; // The setting
   void (*count)(uint32_t* viewports, uint32_t* scissors, uint32_t* overlaps) = nullptr;
   void (*render)(uint32_t width, uint32_t height) = nullptr; // The resolution the game renders at
   void (*seeded)(uint32_t* scaled, uint32_t* viewport_width) = nullptr; // What the last draw of TwoPS had
   TraceFunction trace = nullptr;
   uint32_t (*run_passes)(bool run) = nullptr; // Whether the draws get a pass of Luma's before them. Returns how many did.

   void Open() const { set(true, SIZE.width, SIZE.height); }

   void OpenAt(VkExtent2D game, VkExtent2D output) const
   {
      render(game.width, game.height);
      set(true, output.width, output.height);
   }

   void Close() const { set(false, SIZE.width, SIZE.height); }
};

constexpr Color RED = {{1.f, 0.f, 0.f, 1.f}};
constexpr Color GREEN = {{0.f, 1.f, 0.f, 1.f}};
constexpr VkExtent2D HALF = {SIZE.width / 2, SIZE.height / 2};
constexpr VkRect2D FULL = {{0, 0}, SIZE};
// What a game at a lower resolution draws with. Neither the viewport nor the scissor is inside of the other, and all of it is in the pass's area.
constexpr VkViewport GAME_VIEWPORT = {4.f, 2.f, 32.f, 18.f, 0.25f, 0.75f};
constexpr VkRect2D GAME_SCISSOR = {{0, 4}, {30, 26}};
constexpr VkRect2D GAME = {{4, 4}, {26, 16}}; // Of both
constexpr VkRect2D GAME_AREA = {{0, 0}, {40, 30}};

// A target with the pass to draw to it
struct PassTarget
{
   Image image;
   VkExtent2D size = SIZE;
   VkRenderPass pass = VK_NULL_HANDLE; // Null in the modern mode
   VkFramebuffer framebuffer = VK_NULL_HANDLE;

   void In(VkCommandBuffer commands, const VkRect2D& area, const Record& record, bool secondaries = false) const
   {
      if (modern)
         return InRendering(commands, {GetAttachment(image)}, record, secondaries ? VkRenderingFlags(VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) : 0, area);
      VkRenderPassBeginInfo begin = GetBegin(pass, framebuffer);
      begin.renderArea = area;
      InPass(commands, begin, record, secondaries ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE);
   }
};

PassTarget CreatePassTarget(VkExtent2D size)
{
   PassTarget target = {.image = CreateImage(COLOR, TARGET, {.size = size}), .size = size};
   if (!modern)
   {
      target.pass = CreatePass(COLOR);
      target.framebuffer = CreateFramebuffer(target.pass, {target.image.view}, size);
   }
   return target;
}

void Destroy(const PassTarget& target)
{
   vkDestroyFramebuffer(device, target.framebuffer, nullptr);
   vkDestroyRenderPass(device, target.pass, nullptr);
   Destroy(target.image);
}

void SetRects(VkCommandBuffer commands, Rects rects, const VkViewport& viewport = GAME_VIEWPORT, const VkRect2D& scissor = GAME_SCISSOR, uint32_t count = 1)
{
   const VkViewport viewports[] = {viewport, viewport};
   const VkRect2D scissors[] = {scissor, scissor};
   if (rects == Rects::Dynamic)
   {
      vkCmdSetViewport(commands, 0, count, viewports);
      vkCmdSetScissor(commands, 0, count, scissors);
   }
   else if (rects == Rects::WithCount)
   {
      vkCmdSetViewportWithCount(commands, count, viewports);
      vkCmdSetScissorWithCount(commands, count, scissors);
   }
}

// Every texel: what was drawn over GRAY, in order. Those closer to an edge than `margin` can have anything.
void ExpectDrawn(const std::string& name, const PassTarget& target, const std::vector<std::pair<VkRect2D, Color>>& drawn, int32_t margin = 0)
{
   Run([&](VkCommandBuffer commands) {
      const VkBufferImageCopy region = {.imageSubresource = GetLayers(target.image), .imageExtent = {target.size.width, target.size.height, 1}};
      vkCmdCopyImageToBuffer(commands, target.image.image, LAYOUT, bytes.buffer, 1, &region);
   });
   uint32_t wrong = 0;
   std::string detail;
   for (uint32_t y = 0; y < target.size.height; y++)
   {
      for (uint32_t x = 0; x < target.size.width; x++)
      {
         Color wanted = GRAY;
         bool near_edge = false;
         for (const auto& [rect, color] : drawn)
         {
            const auto is_near = [&](uint32_t texel, int32_t edge) { return int32_t(texel) >= edge - margin && int32_t(texel) < edge + margin; };
            near_edge |= is_near(x, rect.offset.x) || is_near(y, rect.offset.y) || is_near(x, rect.offset.x + int32_t(rect.extent.width)) || is_near(y, rect.offset.y + int32_t(rect.extent.height));
            if (int32_t(x) >= rect.offset.x && int32_t(y) >= rect.offset.y && x < rect.offset.x + rect.extent.width && y < rect.offset.y + rect.extent.height)
               wanted = color;
         }
         const std::array<uint8_t, 4> got = GetBytes(size_t(y) * target.size.width + x);
         if (near_edge || (std::abs(got[0] - wanted.values[0] * 255.f) <= 1.f && std::abs(got[1] - wanted.values[1] * 255.f) <= 1.f))
            continue;
         if (wrong++ == 0)
            detail = "first at " + std::to_string(x) + ", " + std::to_string(y) + ": " + std::to_string(got[0]) + " " + std::to_string(got[1]);
      }
   }
   Expect(name, wrong == 0, std::to_string(wrong) + " texels, " + detail);
}

// What the frames after TestScaling or TestDimensions draw, for the trace
struct ScalingFrame
{
   PassTarget target;
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkRect2D area = GAME_AREA;
   VkExtent2D render = {}; // What the game renders at, none if it's all the same
   PassTarget waiting; // Made before its size was known
};

// Mode::ViewportsOnly: the targets have the output's size, the game draws to a part of them, and in the window all of them is covered
ScalingFrame TestScaling(const ScalingModule& scaling, const Swapchain& swapchain)
{
   const PassTarget target = CreatePassTarget(SIZE), small = CreatePassTarget(HALF);
   const auto get_counts = [&] {
      std::array<uint32_t, 3> counts = {};
      scaling.count(&counts[0], &counts[1], &counts[2]);
      return counts;
   };
   const auto make = [&](PipelineOptions options) {
      options.viewport = GAME_VIEWPORT;
      options.scissor = GAME_SCISSOR;
      return CreatePipeline({.pass = target.pass}, options);
   };
   // One pass with the game's area
   const auto draw = [&](const Record& record, const PassTarget& to) {
      Clear(to.image);
      Run([&](VkCommandBuffer commands) { to.In(commands, to.size.width == SIZE.width ? GAME_AREA : VkRect2D{{0, 0}, HALF}, record); });
   };

   struct Kind
   {
      const char* name;
      PipelineOptions options;
   };

   std::vector<Kind> kinds = {{"fixed", {}}, {"dynamic", {.rects = Rects::Dynamic}}, {"two fixed", {.rect_count = 2}}, {"two dynamic", {.rects = Rects::Dynamic, .rect_count = 2}}};
   if (modern)
      kinds.push_back({"with a count", {.rects = Rects::WithCount}});
   if (has_libraries)
      kinds.insert(kinds.end(), {{"fixed in a library", {.linking = Linking::Libraries}}, {"dynamic in a library", {.linking = Linking::Libraries, .rects = Rects::Dynamic}}});
   for (const Kind& kind : kinds)
   {
      const auto name = [&](const char* what) { return std::string(kind.name) + ": " + what; };
      const Rects rects = kind.options.rects;
      const uint32_t count = kind.options.rect_count;
      const VkPipeline pipeline = make(kind.options);
      const auto draw_first = [&](VkCommandBuffer inside, const Color& color = RED) {
         vkCmdBindPipeline(inside, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         SetRects(inside, rects, GAME_VIEWPORT, GAME_SCISSOR, count);
         Draw(inside, VK_NULL_HANDLE, color);
      };
      draw(draw_first, target);
      ExpectDrawn(name("the game's, without the window"), target, {{GAME, RED}});

      const std::array<uint32_t, 3> before = get_counts();
      scaling.Open();
      draw(draw_first, target);
      const std::array<uint32_t, 3> after = get_counts();
      ExpectDrawn(name("in the window"), target, {{FULL, RED}});
      Expect(name("one of each is counted"), after[0] == before[0] + 1 && after[1] == before[1] + 1 && after[2] == before[2], std::to_string(after[0] - before[0]) + " " + std::to_string(after[1] - before[1]));
      draw(draw_first, small);
      ExpectDrawn(name("a target of another size"), small, {{{{4, 4}, {26, 14}}, RED}});

      // The game sets nothing again between its draws
      draw(
         [&](VkCommandBuffer inside) {
            draw_first(inside);
            scaling.Close();
            Draw(inside, VK_NULL_HANDLE, GREEN);
         },
         target);
      ExpectDrawn(name("the window ends in the pass"), target, {{FULL, RED}, {GAME, GREEN}});
      draw(
         [&](VkCommandBuffer inside) {
            draw_first(inside, GREEN);
            scaling.Open();
            Draw(inside, VK_NULL_HANDLE, RED);
            scaling.Close();
         },
         target);
      ExpectDrawn(name("a pass begun before the window with a part of the target"), target, {{GAME, RED}});
      Clear(target.image);
      Run([&](VkCommandBuffer commands) {
         target.In(commands, FULL, [&](VkCommandBuffer inside) {
            scaling.Open();
            draw_first(inside);
            scaling.Close();
            Draw(inside, VK_NULL_HANDLE, GREEN);
         });
      });
      ExpectDrawn(name("one begun before it with all of the target"), target, {{FULL, RED}, {GAME, GREEN}});

      // Luma's passes leave a viewport of their own
      const uint32_t passes = scaling.run_passes(true);
      scaling.Open();
      draw(
         [&](VkCommandBuffer inside) {
            draw_first(inside, GREEN);
            Draw(inside, VK_NULL_HANDLE, RED);
            scaling.Close();
            Draw(inside, VK_NULL_HANDLE, GREEN);
         },
         target);
      const uint32_t ran = scaling.run_passes(false) - passes;
      Expect(name("Luma's passes ran"), ran == 3, std::to_string(ran));
      ExpectDrawn(name("passes of Luma's before each draw"), target, {{FULL, RED}, {GAME, GREEN}});
      vkDestroyPipeline(device, pipeline, nullptr);
   }

   const VkPipeline fixed = make({}), dynamic = make({.rects = Rects::Dynamic}), other = CreatePipeline({.pass = target.pass}, {.viewport = {0.f, 0.f, 10.f, 10.f, 0.f, 1.f}});
   const auto draw_dynamic = [&](VkCommandBuffer inside) {
      vkCmdBindPipeline(inside, VK_PIPELINE_BIND_POINT_GRAPHICS, dynamic);
      SetRects(inside, Rects::Dynamic);
      Draw(inside, VK_NULL_HANDLE, RED);
   };
   scaling.Open();
   draw(
      [&](VkCommandBuffer inside) {
         Draw(inside, fixed, RED);
         scaling.Close();
         Draw(inside, other, GREEN);
         draw_dynamic(inside);
         Draw(inside, other, GREEN);
      },
      target);
   ExpectDrawn("pipelines with others", target, {{FULL, RED}, {{{0, 0}, {10, 10}}, GREEN}, {GAME, RED}, {{{0, 0}, {10, 10}}, GREEN}});

   scaling.Open();
   draw(
      [&](VkCommandBuffer inside) {
         draw_dynamic(inside);
         SetRects(inside, Rects::Dynamic);
         Draw(inside, VK_NULL_HANDLE, GREEN);
      },
      target);
   scaling.Close();
   ExpectDrawn("the game sets its viewport again in the window", target, {{FULL, GREEN}});

   // Fixed ones that are the target's already
   const VkPipeline whole = CreatePipeline({.pass = target.pass}, {.viewport = {0.f, 0.f, float(SIZE.width), float(SIZE.height), 0.f, 1.f}, .scissor = FULL});
   scaling.Open();
   const std::array<uint32_t, 3> before_whole = get_counts();
   draw([&](VkCommandBuffer inside) { Draw(inside, whole, RED); }, target);
   Expect("a viewport of all the target isn't counted", get_counts() == before_whole);
   ExpectDrawn("a viewport of all the target", target, {{FULL, RED}});

   if (modern) // Before Vulkan 1.1 a height can't be negative
   {
      const VkPipeline top = make({.vertex = "TopVS", .rects = Rects::Dynamic});
      for (const bool flipped : {false, true})
      {
         draw(
            [&](VkCommandBuffer inside) {
               vkCmdBindPipeline(inside, VK_PIPELINE_BIND_POINT_GRAPHICS, top);
               SetRects(inside, Rects::Dynamic, flipped ? VkViewport{0.f, 18.f, 32.f, -18.f, 0.f, 1.f} : VkViewport{0.f, 0.f, 32.f, 18.f, 0.f, 1.f});
               Draw(inside, VK_NULL_HANDLE, RED);
            },
            target);
         ExpectDrawn(flipped ? "a flipped viewport" : "half of a viewport", target, {{{{0, flipped ? int32_t(HALF.height) : 0}, {SIZE.width, HALF.height}}, RED}});
      }
      vkDestroyPipeline(device, top, nullptr);
   }

   // It starts without any dynamic state and leaves none, and what it inherits doesn't tell the pass's area
   {
      const VkCommandBufferInheritanceInfo inheritance = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = modern ? &RENDERING_INHERITANCE : nullptr, .renderPass = target.pass, .framebuffer = target.framebuffer};
      std::vector<VkCommandBuffer> secondaries;
      Clear(target.image);
      Run([&](VkCommandBuffer commands) {
         target.In(commands, GAME_AREA, [&](VkCommandBuffer inside) { draw_dynamic(inside); });
         target.In(
            commands, GAME_AREA,
            [&](VkCommandBuffer inside) {
               ExecuteInPass(
                  inside, inheritance,
                  [&](VkCommandBuffer secondary) {
                     vkCmdBindPipeline(secondary, VK_PIPELINE_BIND_POINT_GRAPHICS, dynamic);
                     SetRects(secondary, Rects::Dynamic);
                     Draw(secondary, VK_NULL_HANDLE, GREEN);
                     Draw(secondary, fixed, GREEN);
                  },
                  secondaries);
            },
            true);
         target.In(commands, GAME_AREA, [&](VkCommandBuffer inside) {
            scaling.Close();
            draw_dynamic(inside);
         });
      });
      Free(secondaries);
      ExpectDrawn("a secondary command buffer between others", target, {{FULL, RED}, {GAME, RED}});
      Clear(target.image);
      scaling.Open();
      Run([&](VkCommandBuffer commands) {
         target.In(
            commands, GAME_AREA, [&](VkCommandBuffer inside) { ExecuteInPass(inside, inheritance, [&](VkCommandBuffer secondary) { Draw(secondary, fixed, GREEN); }, secondaries); }, true);
      });
      Free(secondaries);
      ExpectDrawn("a secondary command buffer keeps the game's", target, {{GAME, GREEN}});
   }

   scaling.enable(false);
   draw(draw_dynamic, target);
   ExpectDrawn("the setting off", target, {{GAME, RED}});
   scaling.enable(true);
   draw(draw_dynamic, target);
   ExpectDrawn("the setting on again", target, {{FULL, RED}});
   Present(swapchain, BRIGHT);
   draw(draw_dynamic, target);
   ExpectDrawn("a present ends the window", target, {{GAME, RED}});

   // Which frame it's of isn't known there (DXVK presents on another thread than it records)
   std::thread([&] { scaling.Open(); }).join();
   Present(swapchain, BRIGHT);
   const uint32_t overlaps = get_counts()[2];
   draw(draw_dynamic, target);
   ExpectDrawn("the window of another thread", target, {{GAME, RED}});
   Expect("the overlap is counted", get_counts()[2] == overlaps + 1);
   scaling.Close();

   // By the shaders' hashes: AddCS opens the window after it, CopyCS closes it before
   const Image storage = CreateImage(COLOR, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER);
   const VkPipeline copy = CreateCompute("CopyCS");
   BindImage(0, storage);
   BindImage(2, storage);
   Dispatch(add_pipeline);
   draw(draw_dynamic, target);
   ExpectDrawn("after the shader that opens the window", target, {{FULL, RED}});
   Dispatch(copy);
   draw(draw_dynamic, target);
   ExpectDrawn("after the one that closes it", target, {{GAME, RED}});
   Destroy(storage);

   // A driver that doesn't make the pipeline as Luma asks: the game gets its own, with its own viewport
   const auto refuse = reinterpret_cast<void (*)(int call, int more)>(GetProcAddress(GetModuleHandleW(L"RefuseLayer.dll"), "RefusePipelines"));
   if (!refuse)
      Fail("RefuseLayer.dll", GetLastError());
   refuse(1, 0);
   const VkPipeline refused = make({});
   refuse(0, 0);
   scaling.Open();
   draw([&](VkCommandBuffer inside) {
      draw_dynamic(inside);
      Draw(inside, refused, GREEN);
   },
      target);
   ExpectDrawn("a pipeline the driver refused to make dynamic", target, {{FULL, RED}, {GAME, GREEN}});
   draw(
      [&](VkCommandBuffer inside) {
         Draw(inside, fixed, RED);
         Draw(inside, refused, RED);
         Draw(inside, fixed, GREEN);
      },
      target);
   ExpectDrawn("one between two that are", target, {{FULL, GREEN}});
   scaling.Close();

   for (const VkPipeline pipeline : {fixed, other, whole, refused})
      vkDestroyPipeline(device, pipeline, nullptr);
   Destroy(small);
   return {target, dynamic};
}

// ---- Rules::custom_dimensions, with the module of VulkanDrawTest (Main.cpp), which has the sizes ----

constexpr VkExtent2D DOUBLED = {48, 28}, HALVED = {80, 44}, ODD = {50, 30}; // The last one is made 1.5 times as large
constexpr VkRect2D DRAWN_AREA = {{0, 0}, {40, 26}};
constexpr VkImageCreateFlags KEEPS_SIZE = VK_IMAGE_CREATE_ALIAS_BIT; // Luma refuses to change such an image

VkDeviceSize GetMemorySize(VkFormat format, VkImageUsageFlags usage, const ImageOptions& options)
{
   const VkImageCreateInfo info = GetImageInfo(format, usage, options);
   VkMemoryRequirements2 told = {.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
   if (modern) // Ahead of the image, which only becomes what the game was told of
   {
      const VkDeviceImageMemoryRequirements asked = {.sType = VK_STRUCTURE_TYPE_DEVICE_IMAGE_MEMORY_REQUIREMENTS, .pCreateInfo = &info};
      vkGetDeviceImageMemoryRequirements(device, &asked, &told);
   }
   VkImage image = VK_NULL_HANDLE;
   Check(vkCreateImage(device, &info, nullptr, &image), "vkCreateImage");
   VkMemoryRequirements requirements = {};
   vkGetImageMemoryRequirements(device, image, &requirements);
   vkDestroyImage(device, image, nullptr);
   return modern && told.memoryRequirements.size != requirements.size ? 0 : requirements.size;
}

void ExpectSize(const std::string& name, VkExtent2D size, VkExtent2D made, VkFormat format = COLOR, VkFormat made_format = COLOR)
{
   const VkDeviceSize found = GetMemorySize(format, TARGET, {.size = size}), wanted = GetMemorySize(made_format, TARGET, {.size = made, .flags = KEEPS_SIZE});
   Expect(name.c_str(), found == wanted, std::to_string(found) + " bytes, wanted " + std::to_string(wanted));
}

ScalingFrame TestDimensions(const ScalingModule& scaling)
{
   const auto whole = [](VkExtent2D size) { return VkRect2D{{0, 0}, size}; };
   const auto fill = [](const PassTarget& to, const Color& left, const Color& right) {
      const auto pack = [](const Color& color) {
         uint32_t packed = 0;
         for (int i = 0; i < 4; i++)
            packed |= uint32_t(color.values[i] * 255.f + 0.5f) << (i * 8);
         return packed;
      };
      for (uint32_t i = 0; i < to.size.width * to.size.height; i++)
      {
         const uint32_t texel = pack(i % to.size.width < to.size.width / 2 ? left : right);
         memcpy(bytes.data + i * sizeof(texel), &texel, sizeof(texel));
      }
      Run([&](VkCommandBuffer commands) {
         CopyFromBuffer(commands, to.image, {.imageSubresource = GetLayers(to.image), .imageExtent = {to.size.width, to.size.height, 1}});
      });
   };
   const auto get_right = [](VkExtent2D size) { return VkRect2D{{int32_t(size.width / 2), 0}, {size.width - size.width / 2, size.height}}; };
   const auto copy = [](const Image& source, const Image& target, VkOffset3D from, VkOffset3D to, VkExtent2D size) {
      const VkImageCopy region = {GetLayers(source), from, GetLayers(target), to, {size.width, size.height, 1}};
      Run([&](VkCommandBuffer commands) { vkCmdCopyImage(commands, source.image, LAYOUT, target.image, LAYOUT, 1, &region); });
   };
   const auto create_kept = [](VkExtent2D size) { return PassTarget{.image = CreateImage(COLOR, TARGET, {.size = size, .flags = KEEPS_SIZE}), .size = size}; };

   ExpectSize("a doubled image's memory", DOUBLED, {96, 56});
   ExpectSize("a halved image's memory", HALVED, {40, 22});
   ExpectSize("the memory of one of another size", ODD, {75, 45});
   ExpectSize("the memory of one with another format too", DOUBLED, {96, 56}, SRGB, VK_FORMAT_R16G16B16A16_SFLOAT);
   ExpectSize("the memory of one without a rule", SIZE, SIZE);

   struct Kind
   {
      const char* name;
      VkExtent2D size;
      int32_t margin; // Around an edge, where scaled copies blend
   };

   for (const Kind& kind : {Kind{"doubled", DOUBLED, 0}, Kind{"halved", HALVED, 3}, Kind{"larger by a half", ODD, 2}, Kind{"without a rule", SIZE, 0}})
   {
      const auto name = [&](const char* what) { return std::string(kind.name) + ": " + what; };
      const PassTarget target = CreatePassTarget(kind.size), kept = create_kept(kind.size);
      const VkRect2D full = whole(kind.size), right = get_right(kind.size);
      const VkViewport viewport = {0.f, 0.f, float(kind.size.width), float(kind.size.height), 0.f, 1.f};
      const auto draw = [&](const VkRect2D& area, const Record& record) {
         Clear(target.image);
         Run([&](VkCommandBuffer commands) { target.In(commands, area, record); });
      };
      std::vector<std::pair<const char*, Rects>> ways = {{"a fixed viewport", Rects::Fixed}, {"a dynamic viewport", Rects::Dynamic}};
      if (modern)
         ways.emplace_back("a viewport with a count", Rects::WithCount);
      for (const auto& [way, rects] : ways)
      {
         const VkPipeline pipeline = CreatePipeline({.pass = target.pass}, {.rects = rects, .viewport = GAME_VIEWPORT, .scissor = GAME_SCISSOR});
         draw(DRAWN_AREA, [&](VkCommandBuffer inside) {
            vkCmdBindPipeline(inside, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
            SetRects(inside, rects);
            Draw(inside, VK_NULL_HANDLE, RED);
         });
         ExpectDrawn(name(way), target, {{GAME, RED}}, kind.margin);
         vkDestroyPipeline(device, pipeline, nullptr);
      }

      // As large as it can be, which some games never change
      const VkPipeline all = CreatePipeline({.pass = target.pass}, {.viewport = viewport, .scissor = {{0, 0}, {INT32_MAX, INT32_MAX}}});
      draw(full, [&](VkCommandBuffer inside) { Draw(inside, all, RED); });
      ExpectColor(name("a shader reads all of it").c_str(), target.image, RED);
      draw(full, [&](VkCommandBuffer inside) {
         Draw(inside, all, RED);
         const VkClearAttachment clear = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color = {.float32 = {0.f, 1.f, 0.f, 1.f}}}};
         const VkClearRect rects[] = {{{{8, 6}, {16, 10}}, 0, 1}, {{{32, 16}, {8, 8}}, 0, 1}};
         vkCmdClearAttachments(inside, 1, &clear, 2, rects);
      });
      ExpectDrawn(name("clears in a pass"), target, {{full, RED}, {{{8, 6}, {16, 10}}, GREEN}, {{{32, 16}, {8, 8}}, GREEN}}, kind.margin);

      // A part of it, cleared as the pass begins
      const VkClearValue red = {.color = {.float32 = {1.f, 0.f, 0.f, 1.f}}};
      const VkRect2D part = {{8, 4}, {24, 16}};
      Clear(target.image);
      if (modern)
      {
         VkRenderingAttachmentInfo color = GetAttachment(target.image);
         color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
         color.clearValue = red;
         const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = part, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color};
         Run([&](VkCommandBuffer commands) {
            vkCmdBeginRendering(commands, &info);
            vkCmdEndRendering(commands);
         });
      }
      else
      {
         const VkRenderPass pass = CreatePass(COLOR, {.load = VK_ATTACHMENT_LOAD_OP_CLEAR});
         const VkFramebuffer framebuffer = CreateFramebuffer(pass, {target.image.view}, kind.size);
         VkRenderPassBeginInfo begin = GetBegin(pass, framebuffer);
         begin.renderArea = part;
         begin.clearValueCount = 1;
         begin.pClearValues = &red;
         Run([&](VkCommandBuffer commands) {
            vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
            vkCmdEndRenderPass(commands);
         });
         vkDestroyFramebuffer(device, framebuffer, nullptr);
         vkDestroyRenderPass(device, pass, nullptr);
      }
      ExpectDrawn(name("a pass that clears its area"), target, {{part, RED}}, kind.margin);

      if (modern)
      {
         const VkPipeline top = CreatePipeline({}, {.vertex = "TopVS", .viewport = {0.f, 20.f, 32.f, -20.f, 0.f, 1.f}});
         draw(DRAWN_AREA, [&](VkCommandBuffer inside) { Draw(inside, top, RED); });
         ExpectDrawn(name("a flipped viewport"), target, {{{{0, 10}, {32, 10}}, RED}}, kind.margin);
         vkDestroyPipeline(device, top, nullptr);

         const VkRenderPass pass = CreatePass(COLOR);
         const VkFramebufferAttachmentImageInfo attachment = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENT_IMAGE_INFO,
            .usage = TARGET,
            .width = kind.size.width,
            .height = kind.size.height,
            .layerCount = 1,
            .viewFormatCount = 1,
            .pViewFormats = &COLOR};
         const VkFramebufferAttachmentsCreateInfo attachments = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_ATTACHMENTS_CREATE_INFO, .attachmentImageInfoCount = 1, .pAttachmentImageInfos = &attachment};
         const VkFramebufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
            .pNext = &attachments,
            .flags = VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT,
            .renderPass = pass,
            .attachmentCount = 1,
            .width = kind.size.width,
            .height = kind.size.height,
            .layers = 1};
         VkFramebuffer imageless = VK_NULL_HANDLE;
         Check(vkCreateFramebuffer(device, &info, nullptr, &imageless), "vkCreateFramebuffer (imageless)");
         const VkRenderPassAttachmentBeginInfo views = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO, .attachmentCount = 1, .pAttachments = &target.image.view};
         VkRenderPassBeginInfo begin = GetBegin(pass, imageless, kind.size);
         begin.pNext = &views;
         const VkPipeline pipeline = CreatePipeline({.pass = pass}, {.viewport = GAME_VIEWPORT, .scissor = GAME_SCISSOR});
         Clear(target.image);
         Run([&](VkCommandBuffer commands) {
            vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
            Draw(commands, pipeline, RED);
            vkCmdEndRenderPass(commands);
         });
         ExpectDrawn(name("an imageless framebuffer"), target, {{GAME, RED}}, kind.margin);
         vkDestroyPipeline(device, pipeline, nullptr);
         vkDestroyFramebuffer(device, imageless, nullptr);
         vkDestroyRenderPass(device, pass, nullptr);
      }

      // With dynamic rendering only the formats are inherited: the first time Luma guesses the size wrong
      const VkPipeline dynamic = CreatePipeline({.pass = target.pass}, {.rects = Rects::Dynamic});
      const VkCommandBufferInheritanceRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
         .colorAttachmentCount = 1,
         .pColorAttachmentFormats = &COLOR,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      const VkCommandBufferInheritanceInfo inheritance = {
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .pNext = modern ? &rendering : nullptr, .renderPass = target.pass, .framebuffer = target.framebuffer};
      for (int i = 0; i < (modern ? 2 : 1); i++)
      {
         std::vector<VkCommandBuffer> secondaries;
         Clear(target.image);
         Run([&](VkCommandBuffer commands) {
            target.In(
               commands, DRAWN_AREA,
               [&](VkCommandBuffer inside) {
                  ExecuteInPass(
                     inside, inheritance,
                     [&](VkCommandBuffer secondary) {
                        vkCmdBindPipeline(secondary, VK_PIPELINE_BIND_POINT_GRAPHICS, dynamic);
                        SetRects(secondary, Rects::Dynamic);
                        Draw(secondary, VK_NULL_HANDLE, RED);
                     },
                     secondaries);
               },
               true);
         });
         Free(secondaries);
      }
      ExpectDrawn(name("a secondary command buffer"), target, {{GAME, RED}}, kind.margin);

      const int32_t copied = kind.margin == 0 ? 2 : kind.margin + 1; // Filtered both ways
      fill(target, RED, GREEN);
      ExpectDrawn(name("from a buffer and back"), target, {{full, RED}, {right, GREEN}}, copied);
      Clear(kept.image);
      copy(target.image, kept.image, {}, {}, kind.size);
      ExpectDrawn(name("a copy to an image that isn't resized"), kept, {{full, RED}, {right, GREEN}}, copied);
      fill(kept, GREEN, RED);
      copy(kept.image, target.image, {}, {}, kind.size);
      ExpectDrawn(name("a copy from one"), target, {{full, GREEN}, {right, RED}}, copied);
      Clear(target.image);
      copy(kept.image, target.image, {2, 2, 0}, {8, 6, 0}, {16, 12});
      ExpectDrawn(name("a copy of a part"), target, {{{{8, 6}, {16, 12}}, GREEN}}, copied);
      {
         const PassTarget second = CreatePassTarget(kind.size);
         Clear(second.image);
         copy(target.image, second.image, {8, 6, 0}, {20, 10, 0}, {16, 12});
         ExpectDrawn(name("a copy between two of a size"), second, {{{{20, 10}, {16, 12}}, GREEN}}, copied);
         Destroy(second);
      }
      fill(kept, GREEN, RED);
      const auto end = [&](int32_t x, int32_t y) { return VkOffset3D{x, y, 1}; };
      const int32_t width = int32_t(kind.size.width), height = int32_t(kind.size.height);
      for (const bool second_version : {false, true})
      {
         if (second_version && !modern)
            continue;
         Clear(target.image);
         Run([&](VkCommandBuffer commands) {
            if (!second_version)
            {
               const VkImageBlit flip = {GetLayers(kept.image), {{width, 0, 0}, end(0, height)}, GetLayers(target.image), {{}, end(width, height)}};
               return vkCmdBlitImage(commands, kept.image.image, LAYOUT, target.image.image, LAYOUT, 1, &flip, VK_FILTER_NEAREST);
            }
            const VkImageBlit2 flip = {.sType = VK_STRUCTURE_TYPE_IMAGE_BLIT_2, .srcSubresource = GetLayers(kept.image), .srcOffsets = {{width, 0, 0}, end(0, height)}, .dstSubresource = GetLayers(target.image), .dstOffsets = {{}, end(width, height)}};
            const VkBlitImageInfo2 info = {.sType = VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2, .srcImage = kept.image.image, .srcImageLayout = LAYOUT, .dstImage = target.image.image, .dstImageLayout = LAYOUT, .regionCount = 1, .pRegions = &flip, .filter = VK_FILTER_NEAREST};
            vkCmdBlitImage2(commands, &info);
         });
         ExpectDrawn(name(second_version ? "a flipped blit, the second version" : "a flipped blit"), target, {{full, RED}, {right, GREEN}}, copied);
      }
      Clear(kept.image);
      Run([&](VkCommandBuffer commands) {
         const VkImageBlit region = {GetLayers(target.image), {{0, 0, 0}, end(8, 8)}, GetLayers(kept.image), {{4, 4, 0}, end(36, 20)}};
         vkCmdBlitImage(commands, target.image.image, LAYOUT, kept.image.image, LAYOUT, 1, &region, VK_FILTER_NEAREST);
      });
      ExpectDrawn(name("a blit from a part of it"), kept, {{{{4, 4}, {32, 16}}, RED}}, copied);

      // Resolves
      const Image sampled = CreateImage(COLOR, TARGET, {.size = kind.size, .samples = samples});
      const Image sampled_kept = CreateImage(COLOR, TARGET, {.size = kind.size, .samples = samples, .flags = KEEPS_SIZE});
      Clear(sampled, RED);
      Clear(sampled_kept, GREEN);
      const VkImageResolve region = {GetLayers(sampled), {4, 4, 0}, GetLayers(target.image), {12, 8, 0}, {20, 12, 1}};
      const std::pair<VkRect2D, Color> resolved = {{{12, 8}, {20, 12}}, RED};
      const auto resolve = [&](const Image& from, const Image& to) {
         Clear(to);
         Run([&](VkCommandBuffer commands) { vkCmdResolveImage(commands, from.image, LAYOUT, to.image, LAYOUT, 1, &region); });
      };
      resolve(sampled, target.image);
      ExpectDrawn(name("a resolve between two of a size"), target, {resolved}, kind.margin);
      resolve(sampled, kept.image);
      ExpectDrawn(name("a resolve to one that isn't resized"), kept, {resolved}, copied);
      resolve(sampled_kept, target.image);
      ExpectDrawn(name("a resolve from one"), target, {{resolved.first, GREEN}}, copied);
      if (!modern)
      {
         const VkRenderPass pass = CreatePass(COLOR, {.resolve = COLOR, .samples = samples});
         const VkFramebuffer framebuffer = CreateFramebuffer(pass, {sampled.view, target.image.view}, kind.size);
         const VkPipeline pipeline = CreatePipeline({.pass = pass, .samples = samples}, {.viewport = GAME_VIEWPORT, .scissor = GAME_SCISSOR});
         Clear(sampled);
         Clear(target.image);
         InPass(pass, framebuffer, [&](VkCommandBuffer inside) { Draw(inside, pipeline, RED); }, kind.size);
         ExpectDrawn(name("a pass's resolve"), target, {{GAME, RED}}, kind.margin);
         vkDestroyPipeline(device, pipeline, nullptr);
         vkDestroyFramebuffer(device, framebuffer, nullptr);
         vkDestroyRenderPass(device, pass, nullptr);
      }

      // Depth, through a buffer and to another image
      const Image depth = CreateImage(DEPTH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER, {.size = kind.size});
      const Image kept_depth = CreateImage(DEPTH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER, {.size = kind.size, .flags = KEEPS_SIZE});
      const VkBufferImageCopy depth_region = {.imageSubresource = GetLayers(depth), .imageExtent = {kind.size.width, kind.size.height, 1}};
      Run([&](VkCommandBuffer commands) {
         vkCmdFillBuffer(commands, bytes.buffer, 0, VK_WHOLE_SIZE, 0x40004000);
         Barrier(commands);
         CopyFromBuffer(commands, depth, depth_region);
      });
      ExpectColor(name("depth from a buffer").c_str(), depth, {{0.25f}}, 1e-4f);
      copy(depth, kept_depth, {}, {}, kind.size);
      ExpectColor(name("a copy of depth").c_str(), kept_depth, {{0.25f}}, 1e-4f);
      memset(bytes.data, 0, 2 * size_t(kind.size.width) * kind.size.height);
      Run([&](VkCommandBuffer commands) { vkCmdCopyImageToBuffer(commands, depth.image, LAYOUT, bytes.buffer, 1, &depth_region); });
      uint16_t last = 0;
      memcpy(&last, bytes.data + 2 * (size_t(kind.size.width) * kind.size.height - 1), sizeof(last));
      Expect(name("depth to a buffer").c_str(), std::abs(int(last) - 0x4000) <= 1, std::to_string(last));

      // The images made before keep their size
      if (kind.size.width == DOUBLED.width)
      {
         scaling.enable(false);
         ExpectSize("the setting off", DOUBLED, DOUBLED);
         draw(full, [&](VkCommandBuffer inside) {
            vkCmdBindPipeline(inside, VK_PIPELINE_BIND_POINT_GRAPHICS, dynamic);
            SetRects(inside, Rects::Dynamic);
            Draw(inside, VK_NULL_HANDLE, RED);
         });
         ExpectDrawn("the setting off, an image made before", target, {{GAME, RED}});
         scaling.enable(true);
         ExpectSize("the setting on again", DOUBLED, {96, 56});
      }

      for (const VkPipeline pipeline : {all, dynamic})
         vkDestroyPipeline(device, pipeline, nullptr);
      for (const Image& image : {sampled, sampled_kept, depth, kept_depth, kept.image})
         Destroy(image);
      Destroy(target);
   }

   // Through the bytes of another format, which has a rule of its own: 1.5 times as large
   {
      const PassTarget color = CreatePassTarget(DOUBLED), back = CreatePassTarget(DOUBLED);
      const Image other = CreateImage(PLAIN, TARGET, {.size = DOUBLED});
      ExpectSize("a rule for a format", DOUBLED, {72, 42}, PLAIN, PLAIN);
      Clear(color.image);
      Clear(back.image, RED);
      copy(color.image, other, {}, {}, DOUBLED);
      copy(other, back.image, {}, {}, DOUBLED);
      ExpectDrawn("copies between two sizes and formats", back, {});
      Destroy(other);
      Destroy(back);
      Destroy(color);
   }
   {
      const Image both = CreateImage(SRGB, TARGET, {.size = DOUBLED});
      const VkBufferImageCopy region = {.imageSubresource = GetLayers(both), .imageExtent = {DOUBLED.width, DOUBLED.height, 1}};
      Clear(both, {{0.f, 0.f, 0.f, 1.f}});
      const VkRenderPass pass = modern ? VK_NULL_HANDLE : CreatePass(SRGB);
      const PassTarget target = {both, DOUBLED, pass, modern ? VK_NULL_HANDLE : CreateFramebuffer(pass, {both.view}, DOUBLED)};
      const VkPipeline pipeline = CreatePipeline({.pass = pass, .colors = {SRGB}}, {.viewport = GAME_VIEWPORT, .scissor = GAME_SCISSOR});
      Run([&](VkCommandBuffer commands) { target.In(commands, DRAWN_AREA, [&](VkCommandBuffer inside) { Draw(inside, pipeline, GRAY); }); });
      Run([&](VkCommandBuffer commands) { vkCmdCopyImageToBuffer(commands, both.image, LAYOUT, bytes.buffer, 1, &region); });
      ExpectBytes("a new size and format: the draw", {137, 137, 137, 64}, 4 * DOUBLED.width + 4);
      ExpectBytes("a new size and format: next to it", {0, 0, 0, 255}, 4 * DOUBLED.width + 3);
      ExpectBytes("a new size and format: the draw's end", {137, 137, 137, 64}, 19 * DOUBLED.width + 29);
      ExpectBytes("a new size and format: past it", {0, 0, 0, 255}, 20 * DOUBLED.width + 29);
      vkDestroyPipeline(device, pipeline, nullptr);
      Destroy(target);
   }

   // What the rules can't have, the game gets as it asked: the log says why (UpgradeCheck.py)
   const auto expect_kept = [](const char* name, VkExtent2D size, uint32_t mips = 1) {
      const VkDeviceSize found = GetMemorySize(COLOR, TARGET, {.size = size, .mips = mips}), wanted = GetMemorySize(COLOR, TARGET, {.size = size, .flags = KEEPS_SIZE, .mips = mips});
      Expect(name, found == wanted && found != 0, std::to_string(found) + " bytes, wanted " + std::to_string(wanted));
   };
   expect_kept("a rule for more layers", {52, 28});
   expect_kept("a rule for a size with fewer mips", {60, 28}, 6);
   expect_kept("a rule for a size no device has", {62, 28});
   Destroy(CreateImage(COLOR, TARGET | VK_IMAGE_USAGE_STORAGE_BIT, {.size = DOUBLED})); // Resized, with a line in the log

   // With an attachment that keeps the game's size: the pass has the smaller one, and the next images made aren't resized
   for (const VkExtent2D size : {ODD, HALVED})
   {
      const auto name = [&](const char* what) { return std::string(size.width == ODD.width ? "a larger target" : "a smaller target") + what; };
      const PassTarget target = CreatePassTarget(size);
      const Image depth = CreateImage(DEPTH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | TRANSFER, {.size = size, .flags = KEEPS_SIZE});
      Clear(target.image);
      const VkRenderPass pass = modern ? VK_NULL_HANDLE : CreatePass(COLOR, {.depth = DEPTH});
      const VkFramebuffer framebuffer = modern ? VK_NULL_HANDLE : CreateFramebuffer(pass, {target.image.view, depth.view}, size);
      const VkPipeline pipeline = CreatePipeline({.pass = pass, .depth = DEPTH}, {.viewport = GAME_VIEWPORT, .scissor = GAME_SCISSOR});
      if (modern)
      {
         const VkRenderingAttachmentInfo color = GetAttachment(target.image), depth_attachment = GetAttachment(depth);
         const VkRenderingInfo info = {
            .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = whole(size), .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthAttachment = &depth_attachment};
         Run([&](VkCommandBuffer commands) {
            vkCmdBeginRendering(commands, &info);
            Draw(commands, pipeline, RED);
            vkCmdEndRendering(commands);
         });
      }
      else
         InPass(pass, framebuffer, [&](VkCommandBuffer inside) { Draw(inside, pipeline, RED); }, size);
      // The game's pixels in the larger one are 1.5 times as small
      ExpectDrawn(name(" with a depth that isn't resized"), target, {{size.width == ODD.width ? VkRect2D{{3, 3}, {17, 10}} : GAME, RED}}, 3);
      expect_kept(name(", the next one made").c_str(), size);
      vkDestroyPipeline(device, pipeline, nullptr);
      vkDestroyFramebuffer(device, framebuffer, nullptr);
      vkDestroyRenderPass(device, pass, nullptr);
      Destroy(depth);
      Destroy(target);
   }

   const PassTarget target = CreatePassTarget(DOUBLED);
   return {target, CreatePipeline({.pass = target.pass}, {.rects = Rects::Dynamic}), DRAWN_AREA};
}

// ---- Scaling::Mode::ResourcesAndViewports, with the module of VulkanDrawTest (Main.cpp) ----

constexpr VkExtent2D RENDER = {320, 180}, LARGER_RENDER = {480, 270}, SMALLER_OUTPUT = {480, 270};
constexpr VkFormat UPGRADED = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkImageUsageFlags DEPTH_TARGET = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER;
constexpr VkImageUsageFlags READ_TARGET = TARGET | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT; // Another kind of image than TARGET

VkExtent2D Halve(VkExtent2D size)
{
   return {size.width / 2, size.height / 2};
}

// Whether Luma made the image in `size`
void ExpectMade(const std::string& name, const Image& image, VkFormat format, VkImageUsageFlags usage, ImageOptions options, VkExtent2D size)
{
   options.size = size;
   options.flags |= KEEPS_SIZE;
   VkMemoryRequirements requirements = {};
   vkGetImageMemoryRequirements(device, image.image, &requirements);
   const VkDeviceSize wanted = GetMemorySize(format, usage, options);
   Expect(name, requirements.size == wanted, std::to_string(requirements.size) + " bytes, wanted " + std::to_string(wanted));
}

// A pass of several attachments, drawn to twice: the first draw teaches Luma, which needs the other attachments' sizes in the next pass
void DrawInPass(const std::vector<Image>& colors, const Image* depth, const Image* resolved, VkExtent2D size, const VkRect2D& drawn, const char* pixel = nullptr)
{
   const VkSampleCountFlagBits count = resolved ? samples : VK_SAMPLE_COUNT_1_BIT;
   std::vector<VkFormat> formats;
   for (const Image& color : colors)
      formats.push_back(color.format);
   VkRenderPass pass = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   if (!modern)
   {
      std::vector<VkAttachmentDescription> attachments;
      std::vector<VkAttachmentReference> references;
      std::vector<VkImageView> views;
      const auto add = [&](const Image& image, VkSampleCountFlagBits attachment_samples) {
         attachments.push_back({.format = image.format, .samples = attachment_samples, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .initialLayout = LAYOUT, .finalLayout = LAYOUT});
         views.push_back(image.view);
         return VkAttachmentReference{uint32_t(views.size() - 1), LAYOUT};
      };
      for (const Image& color : colors)
         references.push_back(add(color, count));
      const VkAttachmentReference second = depth ? add(*depth, count) : resolved ? add(*resolved, VK_SAMPLE_COUNT_1_BIT)
                                                                                 : VkAttachmentReference{};
      const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .colorAttachmentCount = uint32_t(references.size()),
         .pColorAttachments = references.data(),
         .pResolveAttachments = resolved ? &second : nullptr,
         .pDepthStencilAttachment = depth ? &second : nullptr};
      const VkRenderPassCreateInfo info = {
         .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = uint32_t(attachments.size()), .pAttachments = attachments.data(), .subpassCount = 1, .pSubpasses = &subpass};
      Check(vkCreateRenderPass(device, &info, nullptr, &pass), "vkCreateRenderPass");
      framebuffer = CreateFramebuffer(pass, views, size);
   }
   const VkViewport viewport = {float(drawn.offset.x), float(drawn.offset.y), float(drawn.extent.width), float(drawn.extent.height), 0.f, 1.f};
   const VkPipeline pipeline = CreatePipeline({.pass = pass, .colors = formats, .depth = depth ? DEPTH : VK_FORMAT_UNDEFINED, .samples = count}, {.pixel = pixel, .viewport = viewport, .scissor = {{0, 0}, size}});
   for (int i = 0; i < 2; i++)
   {
      Run([&](VkCommandBuffer commands) {
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
         const auto record = [&](VkCommandBuffer inside) { Draw(inside, pipeline, RED, 0.5f); };
         if (!modern)
            return InPass(commands, GetBegin(pass, framebuffer, size), record);
         std::vector<VkRenderingAttachmentInfo> attachments;
         for (const Image& color : colors)
            attachments.push_back(GetAttachment(color));
         if (resolved)
         {
            attachments[0].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            attachments[0].resolveImageView = resolved->view;
            attachments[0].resolveImageLayout = LAYOUT;
         }
         const VkRenderingAttachmentInfo depth_attachment = depth ? GetAttachment(*depth) : VkRenderingAttachmentInfo{};
         const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
            .renderArea = {{0, 0}, size},
            .layerCount = 1,
            .colorAttachmentCount = uint32_t(attachments.size()),
            .pColorAttachments = attachments.data(),
            .pDepthAttachment = depth ? &depth_attachment : nullptr};
         vkCmdBeginRendering(commands, &info);
         record(commands);
         vkCmdEndRendering(commands);
      });
   }
   vkDestroyPipeline(device, pipeline, nullptr);
   vkDestroyFramebuffer(device, framebuffer, nullptr);
   vkDestroyRenderPass(device, pass, nullptr);
}

// The images of a frame, each of a kind of its own
struct ScaledFrame
{
   Image color, depth, second, plain, bloom, copied, storage, outside, shared, paired, paired_depth, multisampled, resolved;

   std::vector<Image> GetAll() const { return {color, depth, second, plain, bloom, copied, storage, outside, shared, paired, paired_depth, multisampled, resolved}; }
};

constexpr uint32_t BLOOM_MIPS = 3;
constexpr VkImageUsageFlags COPIED = VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER, STORED = VK_IMAGE_USAGE_STORAGE_BIT | COPIED;

ScaledFrame CreateScaledFrame(VkExtent2D size)
{
   return {
      .color = CreateImage(COLOR, TARGET, {.size = size}),
      .depth = CreateImage(DEPTH, DEPTH_TARGET, {.size = size}),
      .second = CreateImage(COLOR, READ_TARGET, {.size = size}),
      .plain = CreateImage(PLAIN, TARGET, {.size = size}),
      .bloom = CreateImage(COLOR, TARGET, {.size = Halve(size), .mips = BLOOM_MIPS}),
      .copied = CreateImage(COLOR, COPIED, {.size = size}),
      .storage = CreateImage(COLOR, STORED, {.size = size}),
      .outside = CreateImage(COLOR, READ_TARGET, {.size = size, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT}),
      .shared = CreateImage(COLOR, READ_TARGET, {.size = size, .flags = KEEPS_SIZE}),
      .paired = CreateImage(COLOR, TARGET, {.size = size, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT}),
      .paired_depth = CreateImage(DEPTH, DEPTH_TARGET, {.size = size, .flags = KEEPS_SIZE}),
      .multisampled = CreateImage(COLOR, TARGET, {.size = size, .samples = samples}),
      .resolved = CreateImage(COLOR, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | TRANSFER, {.size = size}),
   };
}

// What the driver leaves in depth images it blits to, which Luma's copies of scaled ones rely on: for the log, 7FFF and 8000 are right and CDCD is nothing.
// `scaled`: one of Luma's, whose last draw is in the middle.
void NoteDepthBlits(const Image& scaled)
{
   constexpr VkImageUsageFlags USAGES[] = {TRANSFER, TRANSFER | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT};
   const auto get_end = [](VkExtent2D size) { return VkOffset3D{int32_t(size.width), int32_t(size.height), 1}; };
   // The middle texel of the target after a blit
   const auto blit = [&](const Image& source, VkExtent2D source_size, const Image& target, VkExtent2D target_size, bool general) {
      const VkImageLayout written = general ? LAYOUT : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, read = general ? LAYOUT : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      memset(bytes.data, 0xCD, sizeof(uint32_t));
      Run([&](VkCommandBuffer commands) {
         Transition(commands, target.image, VK_IMAGE_LAYOUT_UNDEFINED, written, VK_IMAGE_ASPECT_DEPTH_BIT);
         const VkImageBlit region = {GetLayers(source), {{}, get_end(source_size)}, GetLayers(target), {{}, get_end(target_size)}};
         vkCmdBlitImage(commands, source.image, LAYOUT, target.image, written, 1, &region, VK_FILTER_NEAREST);
         Transition(commands, target.image, written, read, VK_IMAGE_ASPECT_DEPTH_BIT);
         const VkBufferImageCopy texel = {.imageSubresource = GetLayers(target), .imageOffset = {int32_t(target_size.width / 2), int32_t(target_size.height / 2), 0}, .imageExtent = {1, 1, 1}};
         vkCmdCopyImageToBuffer(commands, target.image, read, bytes.buffer, 1, &texel);
      });
      uint16_t found = 0;
      memcpy(&found, bytes.data, sizeof(found));
      char text[8];
      snprintf(text, sizeof(text), " %04X", found);
      return std::string(text);
   };
   const Image drawn = CreateImage(DEPTH, DEPTH_TARGET, {.size = WINDOW, .flags = KEEPS_SIZE}), cleared = CreateImage(DEPTH, DEPTH_TARGET, {.size = WINDOW, .flags = KEEPS_SIZE}),
               color = CreateImage(COLOR, READ_TARGET, {.size = WINDOW, .flags = KEEPS_SIZE});
   DrawInPass({color}, &drawn, nullptr, WINDOW, {{0, 0}, WINDOW});
   Run([&](VkCommandBuffer commands) {
      constexpr VkClearDepthStencilValue HALF = {0.5f, 0};
      constexpr VkImageSubresourceRange RANGE = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
      vkCmdClearDepthStencilImage(commands, cleared.image, LAYOUT, &HALF, 1, &RANGE);
   });
   for (const VkImageUsageFlags usage : USAGES)
   {
      const Image same = CreateImage(DEPTH, usage, {.size = WINDOW, .flags = KEEPS_SIZE}), smaller = CreateImage(DEPTH, usage, {.size = RENDER, .flags = KEEPS_SIZE});
      for (const bool general : {false, true})
      {
         printf("  note: depth blits, %s, %s layouts: drawn%s, drawn and scaled%s, cleared%s, cleared and scaled%s, Luma's%s\n", usage == TRANSFER ? "transfer usage alone" : "attachment usage too",
            general ? "general" : "transfer", blit(drawn, WINDOW, same, WINDOW, general).c_str(), blit(drawn, WINDOW, smaller, RENDER, general).c_str(), blit(cleared, WINDOW, same, WINDOW, general).c_str(),
            blit(cleared, WINDOW, smaller, RENDER, general).c_str(), blit(scaled, RENDER, smaller, RENDER, general).c_str());
      }
      Destroy(same);
      Destroy(smaller);
   }
   for (const Image& image : {drawn, cleared, color})
      Destroy(image);
}

// `size`: what the chain's images are in, the game's own before Luma knows them. `keeps_pair`: the pass with the image that can't be scaled is
// known too. A format goes on one image further each time they're made.
void TestScaledFrame(const ScalingModule& scaling, const std::string& name, const ScaledFrame& frame, VkExtent2D game, VkExtent2D output, VkExtent2D size, bool keeps_pair, bool upgraded_formats, bool upgraded_chain)
{
   const bool scaled = size.width != game.width;
   const auto say = [&](const char* what) { return name + ": " + what; };
   const VkFormat format = upgraded_formats ? UPGRADED : COLOR, chain_format = upgraded_chain ? UPGRADED : COLOR;
   // Luma takes it from the images in another format, whose views all get theirs. AMD's need less memory with it.
   const VkImageCreateFlags mutable_flag = upgraded_formats ? 0 : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   ExpectMade(say("the size of a shader's target"), frame.color, format, TARGET, {}, size);
   ExpectMade(say("that of the depth next to it"), frame.depth, DEPTH, DEPTH_TARGET, {}, size);
   ExpectMade(say("that of the first of two targets"), frame.second, COLOR, READ_TARGET, {}, size);
   ExpectMade(say("that of the second"), frame.plain, PLAIN, TARGET, {}, size);
   ExpectMade(say("that of a smaller one with mips"), frame.bloom, chain_format, TARGET, {.mips = BLOOM_MIPS}, Halve(size));
   ExpectMade(say("that of a copy's target"), frame.copied, chain_format, COPIED, {}, size);
   ExpectMade(say("that of a storage image"), frame.storage, chain_format, STORED, {}, size);
   ExpectMade(say("that of one drawn to outside of the window"), frame.outside, format, READ_TARGET, {.flags = mutable_flag}, game);
   ExpectMade(say("that of one whose memory is another's too"), frame.shared, COLOR, READ_TARGET, {}, game);
   if (!scaled || keeps_pair)
      ExpectMade(say("that of one next to such a depth"), frame.paired, format, TARGET, {.flags = mutable_flag}, game);
   ExpectMade(say("that of a multisampled one"), frame.multisampled, format, TARGET, {.samples = samples}, size);

   // Edges the ratio of 4 to 3 leaves whole
   const VkRect2D full = {{0, 0}, game}, drawn = {{24, 12}, {192, 120}}, cleared = {{96, 60}, {60, 48}};
   const int32_t margin = 2 * size.width == 4 * game.width || !scaled ? 0 : 2; // Around an edge, where scaled copies blend
   const auto target = [&](const Image& image) { return PassTarget{.image = image, .size = game}; };
   for (const Image& image : {frame.color, frame.second, frame.copied, frame.storage, frame.outside, frame.shared, frame.multisampled, frame.resolved})
      Clear(image);

   scaling.OpenAt(game, output);
   DrawInPass({frame.color}, &frame.depth, nullptr, game, drawn);
   {
      const VkRenderPass pass = modern ? VK_NULL_HANDLE : CreatePass(COLOR);
      const PassTarget into = {frame.color, game, pass, modern ? VK_NULL_HANDLE : CreateFramebuffer(pass, {frame.color.view}, game)};
      Run([&](VkCommandBuffer commands) {
         into.In(commands, full, [&](VkCommandBuffer inside) {
            const VkClearAttachment clear = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color = {.float32 = {0.f, 1.f, 0.f, 1.f}}}};
            const VkClearRect rect = {cleared, 0, 1};
            vkCmdClearAttachments(inside, 1, &clear, 1, &rect);
         });
      });
      vkDestroyFramebuffer(device, into.framebuffer, nullptr);
      vkDestroyRenderPass(device, pass, nullptr);
   }
   const std::vector<std::pair<VkRect2D, Color>> content = {{drawn, RED}, {cleared, GREEN}};
   ExpectDrawn(say("the draw and the clear"), target(frame.color), content, margin);
   Run([&](VkCommandBuffer commands) {
      const VkBufferImageCopy region = {.imageSubresource = GetLayers(frame.depth), .imageExtent = {game.width, game.height, 1}};
      vkCmdCopyImageToBuffer(commands, frame.depth.image, LAYOUT, bytes.buffer, 1, &region);
   });
   uint16_t depth = 0;
   memcpy(&depth, bytes.data + 2 * (size_t(drawn.offset.y + 4) * game.width + drawn.offset.x + 4), sizeof(depth));
   Expect(say("the depth of the draw"), std::abs(int(depth) - 0x8000) <= 1, std::to_string(depth));

   DrawInPass({frame.second, frame.plain}, nullptr, nullptr, game, drawn);
   uint32_t seeded = 0, viewport_width = 0;
   scaling.seeded(&seeded, &viewport_width);
   Expect(say("what the module's seeds tell"), seeded == (scaled ? 2u : 0u) && viewport_width == drawn.extent.width, std::to_string(seeded) + " scaled, a viewport of " + std::to_string(viewport_width));
   ExpectDrawn(say("the first of two targets"), target(frame.second), {{drawn, RED}}, margin);

   // The shader reads the texel of its position: the part of the source that's as large as the target
   const VkExtent2D half = Halve(game);
   {
      BindImage(0, frame.color);
      Image top = frame.bloom;
      top.view = CreateOwnView(frame.bloom.image, COLOR);
      DrawInPass({top}, nullptr, nullptr, half, {{0, 0}, half}, "SamplePS");
      vkDestroyImageView(device, top.view, nullptr);
      Run([&](VkCommandBuffer commands) {
         for (uint32_t mip = 1; mip < BLOOM_MIPS; mip++)
         {
            const auto get_end = [&](uint32_t level) { return VkOffset3D{int32_t(half.width >> level), int32_t(half.height >> level), 1}; };
            const VkImageBlit region = {{VK_IMAGE_ASPECT_COLOR_BIT, mip - 1, 0, 1}, {{}, get_end(mip - 1)}, {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1}, {{}, get_end(mip)}};
            vkCmdBlitImage(commands, frame.bloom.image, LAYOUT, frame.bloom.image, LAYOUT, 1, &region, VK_FILTER_LINEAR);
            Barrier(commands);
         }
         VkBufferImageCopy regions[BLOOM_MIPS] = {};
         for (uint32_t mip = 0; mip < BLOOM_MIPS; mip++)
            regions[mip] = {.bufferOffset = mip * VkDeviceSize(half.width * half.height * 4), .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 0, 1}, .imageExtent = {half.width >> mip, half.height >> mip, 1}};
         vkCmdCopyImageToBuffer(commands, frame.bloom.image, LAYOUT, bytes.buffer, BLOOM_MIPS, regions);
      });
      for (uint32_t mip = 0; mip < BLOOM_MIPS; mip++)
      {
         const size_t first = mip * size_t(half.width * half.height), width = half.width >> mip;
         const auto get = [&](uint32_t x, uint32_t y) { return first + (y >> mip) * width + (x >> mip); };
         const std::string level = say("mip ") + std::to_string(mip) + " of the smaller one";
         ExpectBytes((level + ", the draw").c_str(), {255, 0, 0, 255}, get(48, 40));
         ExpectBytes((level + ", the clear").c_str(), {0, 255, 0, 255}, get(116, 76));
         ExpectBytes((level + ", next to them").c_str(), {64, 64, 64, 64}, get(8, 40));
      }
   }

   Run([&](VkCommandBuffer commands) {
      const VkImageCopy region = {GetLayers(frame.color), {}, GetLayers(frame.copied), {}, {game.width, game.height, 1}};
      vkCmdCopyImage(commands, frame.color.image, LAYOUT, frame.copied.image, LAYOUT, 1, &region);
   });
   ExpectDrawn(say("a copy"), target(frame.copied), content, margin);

   // The dispatch stays the game's: of a larger image it reads and writes the first texels only
   static const VkPipeline copy = CreateCompute("CopyCS"); // DestroyDevice destroys it
   BindImage(0, frame.color);
   BindImage(2, frame.storage);
   const VkExtent2D written = {game.width, (game.height + 7) / 8 * 8};
   Run([&](VkCommandBuffer commands) {
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, copy);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
      vkCmdDispatch(commands, written.width / 8, written.height / 8, 1);
   });
   const VkExtent2D covered = {std::min(game.width, written.width * game.width / size.width), std::min(game.height, written.height * game.height / size.height)};
   const auto crop = [&](const VkRect2D& rect) {
      return VkRect2D{rect.offset, {std::min(rect.extent.width, covered.width - rect.offset.x), std::min(rect.extent.height, covered.height - rect.offset.y)}};
   };
   ExpectDrawn(say("a dispatch"), target(frame.storage), {{crop(drawn), RED}, {crop(cleared), GREEN}}, margin);

   DrawInPass({frame.multisampled}, nullptr, &frame.resolved, game, drawn);
   ExpectDrawn(say("a pass's resolve"), target(frame.resolved), {{drawn, RED}}, margin);
   for (const Image& kept : {frame.shared, frame.paired})
   {
      const bool pair = kept.image == frame.paired.image;
      Clear(kept);
      DrawInPass({kept}, pair ? &frame.paired_depth : nullptr, nullptr, game, drawn);
      // Until it's made again it's drawn in the depth's size
      if (!pair || !scaled || keeps_pair)
         ExpectDrawn(say(pair ? "a draw next to a depth that can't be scaled" : "a draw to an image that can't be scaled"), target(kept), {{drawn, RED}}, 0);
   }
   scaling.Close();
   DrawInPass({frame.outside}, nullptr, nullptr, game, drawn);
   ExpectDrawn(say("a draw outside of the window"), target(frame.outside), {{drawn, RED}}, 0);
}

ScalingFrame TestResources(const ScalingModule& scaling, bool again, Swapchain& swapchain)
{
   // The game goes on with what it has, and gets the new sizes with the images it makes next
   ScaledFrame frame;
   const auto destroy = [&] {
      for (const Image& image : frame.GetAll())
         Destroy(image);
   };
   const auto blit = [&](const std::string& name) {
      // Red and blue are swapped in the swapchain's format
      const VkRect2D upper = {{}, Halve(RENDER)};
      Clear(frame.color, {{0.f, 0.f, 1.f, 1.f}});
      Clear(frame.copied, GREEN);
      Run([&](VkCommandBuffer commands) {
         const VkImageCopy region = {GetLayers(frame.copied), {}, GetLayers(frame.color), {}, {upper.extent.width, upper.extent.height, 1}};
         vkCmdCopyImage(commands, frame.copied.image, LAYOUT, frame.color.image, LAYOUT, 1, &region);
      });
      Present(swapchain, BRIGHT, nullptr, false, [&](const Image& image) {
         Run([&](VkCommandBuffer commands) {
            const VkImageBlit region = {GetLayers(frame.color), {{}, {int32_t(RENDER.width), int32_t(RENDER.height), 1}}, GetLayers(image), {{}, {int32_t(WINDOW.width), int32_t(WINDOW.height), 1}}};
            vkCmdBlitImage(commands, frame.color.image, LAYOUT, image.image, LAYOUT, 1, &region, VK_FILTER_NEAREST);
         });
         const PassTarget shown = {.image = image, .size = {WINDOW.width / 2, WINDOW.height}}; // As much as the buffer holds
         ExpectDrawn(name, shown, {{{{0, 0}, {WINDOW.width / 2, WINDOW.height}}, RED}, {{{0, 0}, Halve(WINDOW)}, GREEN}});
      });
   };
   for (const bool known : {false, true})
   {
      const bool scaled = again || known;
      // The first frame is the one that teaches Luma, but for a start with the last one's file
      TracedFrame traced;
      const bool is_traced = !known && StartTrace(scaling.trace, [&] { Present(swapchain, BRIGHT); }, traced);
      frame = CreateScaledFrame(RENDER);
      TestScaledFrame(scaling, known ? "made again" : "made first", frame, RENDER, WINDOW, scaled ? WINDOW : RENDER, again, scaled, again);
      blit(known ? "the swapchain, made again" : "the swapchain, made first");
      if (is_traced)
      {
         scaling.trace(false, &traced);
         Expect("the trace's calls that taught Luma", again ? traced.seeds == 0 && traced.propagated == 0 : traced.seeds > 0 && traced.propagated > 0, std::to_string(traced.seeds) + " seeds, " + std::to_string(traced.propagated) + " chained");
      }
      if (known)
         break;
      // The game makes one of a pass's two again: until the other one is too, the pass has the game's size
      const Image first = CreateImage(COLOR, TARGET, {.size = RENDER});
      ExpectMade("one that's made again ahead of the others", first, UPGRADED, TARGET, {}, WINDOW);
      scaling.OpenAt(RENDER, WINDOW);
      DrawInPass({first}, &frame.depth, nullptr, RENDER, {{0, 0}, RENDER});
      scaling.Close();
      Destroy(first);
      destroy();
   }
   NoteDepthBlits(frame.depth);
   constexpr VkRect2D ALL = {{0, 0}, RENDER};
   {
      // Its pass is made before Luma knows it, with one that has its size already
      const Image fresh = CreateImage(PLAIN, READ_TARGET, {.size = RENDER});
      scaling.OpenAt(RENDER, WINDOW);
      DrawInPass({frame.color, fresh}, nullptr, nullptr, RENDER, ALL);
      scaling.Close();
      Destroy(fresh);
      const Image next = CreateImage(COLOR, TARGET, {.size = RENDER}), next_fresh = CreateImage(PLAIN, READ_TARGET, {.size = RENDER});
      ExpectMade("one drawn to with a new one", next, UPGRADED, TARGET, {}, WINDOW);
      ExpectMade("that new one, made again", next_fresh, PLAIN, READ_TARGET, {}, WINDOW);
      Destroy(next);
      Destroy(next_fresh);
   }
   // Nothing is decided about the other one's kind while no image can get another size
   const Image other = CreateImage(PLAIN, READ_TARGET, {.size = RENDER, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT});
   scaling.OpenAt(RENDER, WINDOW);
   scaling.enable(false);
   DrawInPass({frame.color, other}, nullptr, nullptr, RENDER, ALL);
   scaling.enable(true);
   scaling.OpenAt(WINDOW, WINDOW);
   DrawInPass({frame.color, other}, nullptr, nullptr, RENDER, ALL);
   scaling.OpenAt(RENDER, WINDOW);
   scaling.Close();
   Destroy(other);
   {
      const Image next = CreateImage(COLOR, TARGET, {.size = RENDER});
      ExpectMade("one drawn to with another while nothing is scaled", next, UPGRADED, TARGET, {}, WINDOW);
      Destroy(next);
   }
   // Two that are no part of the frame at this resolution. At the next one they are, and one of them is made again.
   const Image early = CreateImage(COLOR, READ_TARGET, {.size = LARGER_RENDER}), early_plain = CreateImage(PLAIN, TARGET, {.size = LARGER_RENDER});
   scaling.OpenAt(RENDER, WINDOW);
   scaling.Close(); // Nothing is learned from the draw
   DrawInPass({early, early_plain}, nullptr, nullptr, LARGER_RENDER, ALL);
   scaling.OpenAt(LARGER_RENDER, WINDOW);
   Destroy(early);
   {
      const Image next = CreateImage(COLOR, READ_TARGET, {.size = LARGER_RENDER});
      ExpectMade("one of the next resolution", next, COLOR, READ_TARGET, {}, WINDOW);
      DrawInPass({next, early_plain}, nullptr, nullptr, LARGER_RENDER, ALL);
      Destroy(next);
      const Image again_made = CreateImage(COLOR, READ_TARGET, {.size = LARGER_RENDER});
      ExpectMade("the same after a draw with one from before", again_made, COLOR, READ_TARGET, {}, WINDOW);
      Destroy(again_made);
   }
   scaling.Close();
   Destroy(early_plain);

   // Another scale: those there are still right, and what's made next follows it
   constexpr VkRect2D DRAWN = {{24, 12}, {192, 120}};
   scaling.OpenAt(LARGER_RENDER, WINDOW);
   Clear(frame.color);
   DrawInPass({frame.color}, &frame.depth, nullptr, RENDER, DRAWN);
   ExpectDrawn("an image of the last scale", {.image = frame.color, .size = RENDER}, {{DRAWN, RED}});
   scaling.Close();
   destroy();
   frame = CreateScaledFrame(LARGER_RENDER);
   TestScaledFrame(scaling, "a larger scale", frame, LARGER_RENDER, WINDOW, WINDOW, true, again, false); // The formats follow the output's size only
   destroy();

   // At the output's resolution, where one of the scaled ones' size is only that of a smaller image
   scaling.OpenAt(WINDOW, WINDOW);
   scaling.Close();
   const Image native = CreateImage(COLOR, TARGET, {.size = RENDER});
   ExpectMade("a game that renders at the output's resolution", native, UPGRADED, TARGET, {}, RENDER);
   Destroy(native);

   Recreate(swapchain, SMALLER_OUTPUT, VK_FORMAT_B8G8R8A8_UNORM);
   Present(swapchain, BRIGHT);
   scaling.OpenAt(RENDER, SMALLER_OUTPUT);
   frame = CreateScaledFrame(RENDER);
   TestScaledFrame(scaling, "a smaller output", frame, RENDER, SMALLER_OUTPUT, SMALLER_OUTPUT, true, true, true);
   destroy();
   Recreate(swapchain, WINDOW, VK_FORMAT_B8G8R8A8_UNORM);
   Present(swapchain, BRIGHT);

   // Made in the game's size while the setting is off
   scaling.OpenAt(RENDER, WINDOW);
   scaling.enable(false);
   const PassTarget waiting = CreatePassTarget(RENDER);
   ExpectMade("the setting off", waiting.image, UPGRADED, TARGET, {}, RENDER);
   scaling.enable(true);
   DrawInPass({waiting.image}, nullptr, nullptr, RENDER, DRAWN);
   scaling.Close();
   const PassTarget target = CreatePassTarget(RENDER);
   ExpectMade("the setting on again", target.image, UPGRADED, TARGET, {}, WINDOW);
   Clear(target.image);
   return {target, CreatePipeline({.pass = target.pass}, {.rects = Rects::Dynamic}), {{0, 0}, RENDER}, RENDER, waiting};
}

// ---- Upgrades switched while the app runs, with the module of VulkanDrawTest (Main.cpp) ----

struct LiveModule
{
   void (*rules)(LiveRules kind) = nullptr;
   bool (*image)(VkImage image, LiveImage* state) = nullptr;
   void (*count)(LiveCounts* counts) = nullptr;
   bool (*set)(const char* key, const char* text) = nullptr;

   LiveCounts Count() const
   {
      LiveCounts counts;
      count(&counts);
      return counts;
   }
};

// Frames that are in flight while the images they use change. Every one adds to what the last left, and reads it: a frame that ran with the wrong
// image, or before its contents were there, shows in all that follow. The views, the framebuffer and the descriptor sets are those of the start.
// One of RefuseLayer.cpp's
template <typename Function>
Function* FindRefusal(const char* name)
{
   const auto found = reinterpret_cast<Function*>(GetProcAddress(GetModuleHandleW(L"RefuseLayer.dll"), name));
   if (!found)
      Fail(name, GetLastError());
   return found;
}

class LiveApp
{
public:
   static constexpr uint32_t SLOTS = 3;
   static constexpr float STEP = 4.f / 255.f; // No format rounds it
   static constexpr uint32_t TOP = 9; // Rows with green too, away from the texels ReadCS reads
   static constexpr VkExtent2D STORED = {32, 18};
   static constexpr VkFormat PACKED = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   static constexpr Color KEPT = {{0.2f, 0.4f, 0.6f, 1.f}};

   bool ahead = false; // A frame is recorded before the one before it is submitted
   bool draws = true;
   bool in_secondaries = false; // Of the frame
   bool refuses = false; // The driver refuses each frame's submit, and one of its first command buffer, before the app does it again
   int allocations = -1; // Those a present gets, the others are refused. All with -1.
   VkCommandBuffer kept = VK_NULL_HANDLE; // Submitted before every frame
   VkCommandBuffer kept_end = VK_NULL_HANDLE; // Right after it: goes on with its dynamic rendering, and has an image it hasn't

   LiveApp(const Swapchain& swapchain, VkDescriptorSetLayout set_layout)
       : swapchain(swapchain), target(CreateImage(COLOR)), depth(CreateImage(DEPTH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER)),
         stored(CreateImage(COLOR, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER, {.size = STORED})), packed(CreateImage(PACKED)),
         kept_depth(CreateImage(DEPTH, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | TRANSFER)),
         multisampled(CreateImage(COLOR, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, {.samples = samples}))
   {
      if (!modern)
      {
         pass = CreatePass(COLOR, {.depth = DEPTH});
         // Any that is compatible will do, and may go before the framebuffer
         const VkRenderPass first = CreatePass(COLOR, {.depth = DEPTH});
         framebuffer = CreateFramebuffer(first, {target.view, depth.view});
         vkDestroyRenderPass(device, first, nullptr);
      }
      const Targets targets = {.pass = pass, .depth = DEPTH};
      fill = CreatePipeline(targets, {.additive = true});
      top = CreatePipeline(targets, {.additive = true, .vertex = "TopVS", .viewport = {0.f, 0.f, float(SIZE.width), float(TOP * 2), 0.f, 1.f}});
      constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, SLOTS}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, SLOTS}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, SLOTS}};
      const VkDescriptorPool sets = CreateSetPool(SLOTS, SIZES);
      for (Slot& slot : slots)
      {
         slot.commands = AllocateCommands(pool);
         slot.secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
         slot.present = AllocateCommands(pool);
         slot.done = CreateFence(VK_FENCE_CREATE_SIGNALED_BIT);
         slot.acquired = CreateSemaphoreObject();
         slot.texels = CreateBuffer(sizeof(Texels), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
         slot.set = AllocateSet(sets, set_layout);
      }
      WriteSets();
      for (size_t i = 0; i < swapchain.images.size(); i++)
         rendered.push_back(CreateSemaphoreObject());
      constexpr VkClearDepthStencilValue VALUE = {0.25f, 0};
      constexpr VkImageSubresourceRange RANGE = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
      Run([&](VkCommandBuffer commands) { vkCmdClearDepthStencilImage(commands, kept_depth.image, LAYOUT, &VALUE, 1, &RANGE); });
      Clear(packed, KEPT);
   }

   void Destroy()
   {
      Flush();
      Check(vkDeviceWaitIdle(device), "vkDeviceWaitIdle");
      for (Slot& slot : slots)
         DropTemporary(slot);
      vkDestroyPipeline(device, fill, nullptr);
      vkDestroyPipeline(device, top, nullptr);
      vkDestroyFramebuffer(device, framebuffer, nullptr);
      vkDestroyRenderPass(device, pass, nullptr);
      for (const Image& image : {target, depth, stored, packed, kept_depth, multisampled})
         ::Destroy(image);
   }

   // Once no frame uses them
   void WriteSets()
   {
      for (const Slot& slot : slots)
      {
         const VkDescriptorImageInfo read = {VK_NULL_HANDLE, target.view, LAYOUT}, written = {VK_NULL_HANDLE, stored.view, LAYOUT};
         const VkDescriptorBufferInfo texels = {slot.texels.buffer, 0, VK_WHOLE_SIZE};
         VkWriteDescriptorSet writes[3] = {};
         for (uint32_t i = 0; i < 3; i++)
            writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = slot.set, .dstBinding = i, .descriptorCount = 1};
         writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
         writes[0].pImageInfo = &read;
         writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
         writes[1].pBufferInfo = &texels;
         writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
         writes[2].pImageInfo = &written;
         vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);
      }
   }

   // The images start at nothing again with the next frame
   void Restart() { restarts = true; }

   void Frame()
   {
      Record(slots[recorded++ % SLOTS]);
      if (recorded - submitted > (ahead ? 1u : 0u))
         Submit(slots[submitted++ % SLOTS]);
      PumpMessages();
   }

   void Frames(uint32_t count)
   {
      for (uint32_t i = 0; i < count; i++)
         Frame();
   }

   void Flush()
   {
      while (submitted != recorded)
         Submit(slots[submitted++ % SLOTS]);
      for (Slot& slot : slots)
         Finish(slot);
   }

   // One the app submits again and again, which adds a step too
   void Keep(bool in_halves = false)
   {
      kept = AllocateCommands(pool);
      const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT};
      Check(vkBeginCommandBuffer(kept, &info), "vkBeginCommandBuffer");
      if (in_halves)
      {
         kept_end = AllocateCommands(pool);
         Check(vkBeginCommandBuffer(kept_end, &info), "vkBeginCommandBuffer");
         for (const Image* const image : {&target, &depth})
            Transition(kept, image->image, LAYOUT, LAYOUT, GetAspects(image->format));
         BeginRendering(kept, VK_RENDERING_SUSPENDING_BIT);
         vkCmdEndRendering(kept);
         BeginRendering(kept_end, VK_RENDERING_RESUMING_BIT);
         Draws(kept_end);
         vkCmdEndRendering(kept_end);
         Barrier(kept_end);
         Transition(kept_end, packed.image, LAYOUT, LAYOUT);
         End(kept);
         return End(kept_end);
      }
      Touch(kept);
      DrawPass(kept, VK_NULL_HANDLE);
      Barrier(kept);
      End(kept);
   }

   void DropKept()
   {
      Flush();
      for (VkCommandBuffer* const commands : {&kept, &kept_end})
         vkFreeCommandBuffers(device, pool, 1, commands);
      kept = kept_end = VK_NULL_HANDLE;
   }

   // All the frames since the last call, and what the images have now
   void ExpectFrames(const std::string& name)
   {
      Flush();
      Expect(name + ": every frame's target", bad_frames.empty(), bad_frames);
      bad_frames.clear();
      ExpectColor(name + ": the target", target, {{total, 0.f, 0.f, 1.f}});
      ExpectColor(name + ": the storage image", stored, {{total_stored, 0.f, 0.f, total_stored}});
      ExpectKept(name);
      // Converted, and scaled, back to what the game expects: the rows next to the edge are filtered
      memset(bytes.data, 0xCD, SIZE.width * SIZE.height * 4);
      Run([&](VkCommandBuffer commands) { CopyToBuffer(commands, target); });
      const auto get_byte = [](float value) { return uint8_t(std::lround(std::clamp(value, 0.f, 1.f) * 255.f)); };
      const uint8_t red = get_byte(total), green = get_byte(total_top);
      ExpectBytes((name + ": a copy to a buffer, its first texel").c_str(), {red, green, 0, 255});
      ExpectBytes((name + ": a copy to a buffer, above the edge").c_str(), {red, green, 0, 255}, (TOP - 3) * SIZE.width + 5);
      ExpectBytes((name + ": a copy to a buffer, below the edge").c_str(), {red, 0, 0, 255}, (TOP + 2) * SIZE.width + 5);
      ExpectBytes((name + ": a copy to a buffer, its last texel").c_str(), {red, 0, 0, 255}, SIZE.width * SIZE.height - 1);
   }

   // Those no frame draws to
   void ExpectKept(const std::string& name)
   {
      Flush();
      ExpectColor(name + ": an image that is only kept", packed, KEPT);
      ExpectColor(name + ": a depth image that is only kept", kept_depth, {{0.25f}});
   }

   const Swapchain& swapchain;
   Image target, depth, stored, packed, kept_depth, multisampled;

private:
   struct Slot
   {
      VkCommandBuffer commands = VK_NULL_HANDLE;
      VkCommandBuffer secondary = VK_NULL_HANDLE;
      VkCommandBuffer present = VK_NULL_HANDLE;
      VkFence done = VK_NULL_HANDLE;
      VkSemaphore acquired = VK_NULL_HANDLE;
      VkDescriptorSet set = VK_NULL_HANDLE;
      Buffer texels;
      Image temporary; // Made and destroyed with each frame
      VkFramebuffer framebuffer = VK_NULL_HANDLE;
      float expected = 0.f;
      uint32_t frame = 0;
      bool restarts = false;
      bool draws = false;
      bool submitted = false;
   };

   // A storage image that is written to needs no barrier of its own, as with DXVK: only its descriptors tell its layout
   void Touch(VkCommandBuffer commands)
   {
      for (const Image* const image : {&target, &depth, &stored, &packed, &kept_depth})
      {
         if (image == &stored && draws)
            continue;
         if (!modern)
         {
            Transition(commands, image->image, LAYOUT, LAYOUT, GetAspects(image->format));
            continue;
         }
         const VkImageMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
            .oldLayout = LAYOUT,
            .newLayout = LAYOUT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image->image,
            .subresourceRange = {GetAspects(image->format), 0, 1, 0, 1}};
         const VkDependencyInfo info = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
         vkCmdPipelineBarrier2(commands, &info);
      }
   }

   void Draws(VkCommandBuffer commands) const
   {
      Draw(commands, fill, {{STEP, 0.f, 0.f, 1.f}}, 0.5f);
      Draw(commands, top, {{0.f, STEP, 0.f, 1.f}}, 0.5f);
   }

   void BeginRendering(VkCommandBuffer commands, VkRenderingFlags flags = 0) const
   {
      VkRenderingAttachmentInfo color = GetAttachment(target);
      const VkRenderingAttachmentInfo depth_attachment = GetAttachment(depth);
      color.resolveImageView = flags ? VK_NULL_HANDLE : packed.view; // It means nothing without a resolve mode
      color.resolveImageLayout = LAYOUT;
      const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
         .flags = flags,
         .renderArea = {{0, 0}, SIZE},
         .layerCount = 1,
         .colorAttachmentCount = 1,
         .pColorAttachments = &color,
         .pDepthAttachment = &depth_attachment};
      vkCmdBeginRendering(commands, &info);
   }

   void DrawPass(VkCommandBuffer commands, VkCommandBuffer secondary)
   {
      if (modern)
      {
         BeginRendering(commands);
         Draws(commands);
         return vkCmdEndRendering(commands);
      }
      if (secondary == VK_NULL_HANDLE)
         return InPass(commands, GetBegin(pass, framebuffer), [&](VkCommandBuffer inside) { Draws(inside); });
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = pass, .framebuffer = framebuffer};
      Begin(secondary, &inheritance);
      Draws(secondary);
      End(secondary);
      InPass(commands, GetBegin(pass, framebuffer), [&](VkCommandBuffer inside) { vkCmdExecuteCommands(inside, 1, &secondary); }, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
   }

   void DropTemporary(Slot& slot)
   {
      vkDestroyFramebuffer(device, std::exchange(slot.framebuffer, VK_NULL_HANDLE), nullptr);
      ::Destroy(std::exchange(slot.temporary, {}));
   }

   void Finish(Slot& slot)
   {
      if (!std::exchange(slot.submitted, false))
         return;
      Wait(slot.done);
      if (!slot.draws)
         return;
      Texels texels;
      memcpy(&texels, slot.texels.data, sizeof(texels));
      const Color wanted = {{slot.expected, 0.f, 0.f, 1.f}};
      if (IsNear(texels.middle, wanted, STEP * 0.4f, 4) && IsNear(texels.last, wanted, STEP * 0.4f, 4))
         return;
      char text[160];
      snprintf(text, sizeof(text), "%sframe %u has %.4f %.4f and %.4f, wanted %.4f", bad_frames.empty() ? "" : "; ", slot.frame, texels.middle.values[0], texels.middle.values[1], texels.last.values[0], slot.expected);
      if (bad_frames.size() < 1000)
         bad_frames += text;
   }

   void Record(Slot& slot)
   {
      Finish(slot);
      DropTemporary(slot);
      slot.temporary = MakeImage(COLOR);
      slot.restarts = std::exchange(restarts, false);
      slot.draws = draws;
      slot.frame = recorded;
      const VkCommandBuffer commands = slot.commands;
      Begin(commands);
      Transition(commands, slot.temporary.image, VK_IMAGE_LAYOUT_UNDEFINED, LAYOUT);
      Touch(commands);
      if (slot.restarts)
      {
         constexpr VkClearColorValue NOTHING = {};
         for (const Image* const image : {&target, &stored})
            vkCmdClearColorImage(commands, image->image, LAYOUT, &NOTHING, 1, &COLOR_RANGE);
         Barrier(commands);
      }
      if (draws)
      {
         if (!modern)
         {
            slot.framebuffer = CreateFramebuffer(pass, {slot.temporary.view, depth.view});
            InPass(commands, GetBegin(pass, slot.framebuffer), [&](VkCommandBuffer inside) { Draws(inside); });
            Barrier(commands);
         }
         DrawPass(commands, in_secondaries ? slot.secondary : VK_NULL_HANDLE);
         Barrier(commands);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &slot.set, 0, nullptr);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, read_pipeline);
         vkCmdDispatch(commands, 1, 1, 1);
         constexpr Push ADDED = {.color = {{STEP, 0.f, 0.f, STEP}}};
         vkCmdPushConstants(commands, layout, VK_SHADER_STAGE_ALL, 0, sizeof(ADDED), &ADDED);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, add_pipeline);
         vkCmdDispatch(commands, 4, 3, 1);
         Barrier(commands);
      }
      End(commands);
   }

   void Submit(Slot& slot)
   {
      uint32_t index = 0;
      Check(vkAcquireNextImageKHR(device, swapchain.handle, UINT64_MAX, slot.acquired, VK_NULL_HANDLE, &index), "vkAcquireNextImageKHR");
      Begin(slot.present);
      Transition(slot.present, swapchain.images[index].image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
      End(slot.present);
      std::vector<VkCommandBuffer> commands = {slot.commands, slot.present};
      if (kept != VK_NULL_HANDLE)
      {
         if (kept_end != VK_NULL_HANDLE)
            commands.insert(commands.begin(), kept_end);
         commands.insert(commands.begin(), kept);
         total += STEP;
         total_top += STEP;
      }
      if (slot.restarts)
         total = total_top = total_stored = 0.f;
      if (slot.draws)
      {
         total += STEP;
         total_top += STEP;
         total_stored += STEP;
         slot.expected = total;
      }
      slot.submitted = true;
      Check(vkResetFences(device, 1, &slot.done), "vkResetFences");
      constexpr VkPipelineStageFlags WAIT = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
      const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .waitSemaphoreCount = 1,
         .pWaitSemaphores = &slot.acquired,
         .pWaitDstStageMask = &WAIT,
         .commandBufferCount = uint32_t(commands.size()),
         .pCommandBuffers = commands.data(),
         .signalSemaphoreCount = 1,
         .pSignalSemaphores = &rendered[index]};
      if (refuses)
      {
         static const auto refuse = FindRefusal<void(int)>("RefuseSubmits");
         // The contents of all of them end where they were, those of the first alone would not
         const VkSubmitInfo first = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = kept_end != VK_NULL_HANDLE ? 2u : 1u, .pCommandBuffers = commands.data()};
         for (const auto& [submit, fence] : {std::pair(info, slot.done), std::pair(first, VkFence(VK_NULL_HANDLE))})
         {
            refuse(1);
            const VkResult refused = vkQueueSubmit(queue, 1, &submit, fence);
            if (refused != VK_ERROR_OUT_OF_DEVICE_MEMORY)
               Fail("the refused vkQueueSubmit", refused);
         }
      }
      Check(vkQueueSubmit(queue, 1, &info, slot.done), "vkQueueSubmit");
      if (allocations < 0)
         return ::Present(queue, swapchain.handle, index, rendered[index]);
      static const auto refuse = FindRefusal<void(int, int)>("RefuseAllocations");
      refuse(allocations, INT32_MAX);
      ::Present(queue, swapchain.handle, index, rendered[index]);
      refuse(0, 0);
   }

   VkRenderPass pass = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   VkPipeline fill = VK_NULL_HANDLE, top = VK_NULL_HANDLE;
   std::array<Slot, SLOTS> slots;
   std::vector<VkSemaphore> rendered;
   uint32_t recorded = 0, submitted = 0;
   bool restarts = true;
   float total = 0.f, total_top = 0.f, total_stored = 0.f;
   std::string bad_frames;
};

constexpr const char* UPGRADES_SETTING = "Luma.Resources.Upgrades";
constexpr uint32_t FOLLOWED_WITHIN = 12; // Frames

void TestLive(const LiveModule& module, LiveApp& app)
{
   constexpr VkFormat UPGRADED = VK_FORMAT_R16G16B16A16_SFLOAT;
   constexpr VkExtent2D LARGER = {96, 54};
   const auto expect_image = [&](const std::string& name, const Image& image, VkFormat format, VkExtent2D size, std::string_view reason = {}) {
      LiveImage state = {.format = image.format, .size = size};
      module.image(image.image, &state);
      Expect(name, state.format == format && state.size.width == size.width && state.size.height == size.height && (reason.empty() ? state.reason[0] == 0 : std::string_view(state.reason).contains(reason)),
         "VkFormat " + std::to_string(state.format) + ", " + std::to_string(state.size.width) + "x" + std::to_string(state.size.height) + ", \"" + state.reason + "\"");
   };
   // The images after some frames with other rules
   const auto expect_all = [&](const std::string& name, LiveRules rules, bool on = true) {
      const bool format = on && (rules == LiveRules::Format || rules == LiveRules::FormatAndSize), size = rules == LiveRules::Size || rules == LiveRules::FormatAndSize;
      expect_image(name + ": the target is another image", app.target, format ? UPGRADED : COLOR, size ? LARGER : SIZE);
      if (rules != LiveRules::Depth)
         expect_image(name + ": the depth image", app.depth, DEPTH, size ? LARGER : SIZE);
      expect_image(name + ": the storage image", app.stored, format ? UPGRADED : COLOR, LiveApp::STORED);
      expect_image(name + ": the image of another format", app.packed, on && rules == LiveRules::OtherFormat ? UPGRADED : LiveApp::PACKED, size ? LARGER : SIZE);
   };
   // What each of the app's images is now, and why
   const auto describe = [&] {
      std::string text;
      const std::pair<const char*, const Image*> images[] = {{"the target", &app.target}, {"the depth", &app.depth}, {"the storage image", &app.stored}, {"the one of another format", &app.packed},
         {"the kept depth", &app.kept_depth}, {"the multisampled one", &app.multisampled}};
      for (const auto& [name, image] : images)
      {
         LiveImage state;
         text += std::string(text.empty() ? "" : ", ") + name;
         if (!module.image(image->image, &state))
            text += " is the app's";
         else
            text += " has VkFormat " + std::to_string(state.format) + " for " + std::to_string(image->format) + (state.reason[0] ? std::string(" (") + state.reason + ")" : "");
      }
      return text;
   };
   const auto change = [&](const std::string& name, LiveRules rules) {
      app.Restart();
      app.Frames(4);
      module.rules(rules);
      app.Frames(FOLLOWED_WITHIN);
      app.ExpectFrames(name);
      expect_all(name, rules);
   };

   app.Frames(4);
   app.ExpectFrames("nothing asked for");
   expect_all("nothing asked for", LiveRules::None);
   Expect("nothing asked for: nothing is made again", module.Count().switched == 0 && module.Count().switches == 0);

   change("a format", LiveRules::Format);
   expect_image("a format: a multisampled image keeps its own", app.multisampled, COLOR, SIZE, "multisampled");
   const LiveCounts counts = module.Count();
   // The target and the storage image, with 8 bytes a texel and as much more as the driver likes. Each of a frame's images can be one too.
   constexpr uint64_t LEAST = (SIZE.width * SIZE.height + LiveApp::STORED.width * LiveApp::STORED.height) * 8;
   const std::string found = std::to_string(counts.switched) + " made again in " + std::to_string(counts.bytes) + " bytes, " + std::to_string(counts.behind) + " behind, " +
      std::to_string(counts.copies) + " copies: " + describe();
   printf("  note: live, %s\n", found.c_str());
   Expect("a format: the counts", counts.switched >= 2 && counts.behind == 1 && counts.bytes >= LEAST && counts.copies >= 2, found);
   // Values the game's format has none of, from objects the app makes now, there and back
   DrawTo(app.target);
   ExpectColor("a format: a draw above 1", app.target, BRIGHT);
   Clear(app.stored, BRIGHT);
   ExpectColor("a format: a clear above 1", app.stored, BRIGHT);
   const Image copied = CreateImage(COLOR);
   Copy(app.target, copied);
   ExpectColor("a format: a copy to an image that was made with it", copied, BRIGHT);
   Clear(copied);
   Blit(app.target, copied);
   ExpectColor("a format: a blit to an image that was made with it", copied, BRIGHT);
   Copy(copied, app.target);
   ExpectColor("a format: a copy from it", app.target, BRIGHT);

   // Those the app writes now stay the same through all that follows
   app.Flush();
   app.WriteSets();

   app.draws = false;
   Expect("off: the setting", module.set(UPGRADES_SETTING, "false"));
   app.Frames(FOLLOWED_WITHIN);
   app.Flush();
   expect_all("off", LiveRules::Format, false);
   ExpectColor("off: the target as the game's format has it", app.target, Bright(false));
   ExpectColor("off: the storage image as the game's format has it", app.stored, Bright(false));
   ExpectColor("off: an image that was made with it", copied, BRIGHT); // Until it's used: nothing tells its layout
   DrawTo(app.target);
   ExpectColor("off: a draw above 1", app.target, Bright(false));
   app.draws = true;
   app.Restart();
   app.Frames(4);
   app.ExpectFrames("off");

   app.ahead = true;
   app.Restart();
   app.Frames(4);
   Expect("on again: the setting", module.set(UPGRADES_SETTING, "true"));
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("on again, with frames recorded ahead");
   expect_all("on again, with frames recorded ahead", LiveRules::Format);

   change("another format, with frames recorded ahead", LiveRules::OtherFormat);
   change("a size, with frames recorded ahead", LiveRules::Size);
   change("a format too, with frames recorded ahead", LiveRules::FormatAndSize);
   change("a size less, with frames recorded ahead", LiveRules::Format);
   change("nothing, with frames recorded ahead", LiveRules::None);
   app.ahead = false;
   change("a format and a size", LiveRules::FormatAndSize);
   change("nothing again", LiveRules::None);

   change("a depth format", LiveRules::Depth);
   for (const Image* const image : {&app.depth, &app.kept_depth})
      expect_image("a depth format: it keeps its own", *image, DEPTH, SIZE, "depth formats can't be converted");
   change("no depth format", LiveRules::None);

   // Twice in the time one takes
   app.Restart();
   module.rules(LiveRules::Format);
   app.Frames(1);
   module.rules(LiveRules::FormatAndSize);
   app.Frames(2);
   module.rules(LiveRules::Size);
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("changed while changing");
   expect_all("changed while changing", LiveRules::Size);
   change("back from there", LiveRules::None);

   Destroy(copied); // The app no longer uses it: Luma would wait for it, and watch the command buffers meanwhile
   app.Frames(4);
   // A clash of sizes is one of the rules then
   change("a size alone", LiveRules::Size);
   {
      const auto expect_size = [&](const char* name, VkExtent2D size) {
         const Image made = CreateImage(COLOR, READ_TARGET, {.size = SIZE});
         ExpectMade(name, made, COLOR, READ_TARGET, {}, size);
         return made;
      };
      const Image resized = expect_size("a size alone: an image with a rule", LARGER), fixed = CreateImage(COLOR, READ_TARGET, {.size = SIZE, .flags = KEEPS_SIZE});
      DrawInPass({resized, fixed}, nullptr, nullptr, SIZE, FULL);
      const Image kept = expect_size("a size alone: one made after a clash", SIZE);
      for (const Image& image : {resized, fixed, kept})
         Destroy(image);
      module.rules(LiveRules::OtherSize);
      Destroy(expect_size("a size alone: one made after other rules", {128, 72}));
   }
   change("no size", LiveRules::None);

   // The device has no memory for all of a pass's images: they still have one size
   for (int allocations = 1; allocations < 4; allocations++)
   {
      const std::string name = "memory for " + std::to_string(allocations) + " of the images";
      app.Restart();
      app.Frames(4);
      app.allocations = allocations;
      module.rules(LiveRules::Size);
      app.Frames(FOLLOWED_WITHIN);
      app.allocations = -1;
      app.ExpectFrames(name);
      LiveImage target = {.size = SIZE}, depth = target;
      module.image(app.target.image, &target);
      module.image(app.depth.image, &depth);
      Expect(name + ": a pass's have one size", target.size.width == depth.size.width, std::to_string(target.size.width) + " and " + std::to_string(depth.size.width));
      change(name + ", and none asked for", LiveRules::None);
   }
   // What a secondary command buffer from before the change does to a layout isn't known
   {
      const Image moved = CreateImage(COLOR);
      Clear(moved, LiveApp::KEPT);
      app.Restart();
      app.Frames(4);
      const VkCommandBuffer secondary = AllocateCommands(pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
      Begin(secondary, &inheritance, false);
      Transition(secondary, moved.image, LAYOUT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      End(secondary);
      module.rules(LiveRules::Format);
      app.Frames(1);
      Run([&](VkCommandBuffer commands) {
         Transition(commands, moved.image, LAYOUT, LAYOUT);
         vkCmdExecuteCommands(commands, 1, &secondary);
      });
      app.Frames(FOLLOWED_WITHIN);
      app.ExpectFrames("a secondary command buffer from before");
      expect_image("a secondary command buffer from before: its image waits", moved, COLOR, SIZE, "hasn't drawn to it");
      Run([&](VkCommandBuffer commands) { Transition(commands, moved.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, LAYOUT); });
      app.Frames(FOLLOWED_WITHIN);
      expect_image("a secondary command buffer from before: its image once it's known", moved, UPGRADED, SIZE);
      ExpectColor("a secondary command buffer from before: its contents", moved, LiveApp::KEPT);
      vkFreeCommandBuffers(device, pool, 1, &secondary);
      Destroy(moved);
      change("nothing after it", LiveRules::None);
   }
   // The app can submit it as long as it's there, and it has the images of when it was recorded
   app.Restart();
   app.Frames(1);
   app.Keep();
   module.rules(LiveRules::FormatAndSize);
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("a kept command buffer");
   expect_image("a kept command buffer: the target waits", app.target, COLOR, SIZE, "keeps command buffers from before the change");
   app.DropKept();
   app.Restart();
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("no kept command buffer");
   expect_all("no kept command buffer", LiveRules::FormatAndSize);

   // Recorded once the change is known, before the images are there
   app.Restart();
   module.rules(LiveRules::Size);
   app.Frames(1);
   app.Keep(modern);
   const uint32_t copies = module.Count().copies;
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("a command buffer kept from the middle of a change");
   app.refuses = true;
   app.Frames(4);
   app.refuses = false;
   app.Frames(2);
   app.ExpectFrames("submits the driver refused");
   expect_all("a command buffer kept from the middle of a change", LiveRules::Size);
   Expect("a command buffer kept from the middle of a change: the contents go back and forth", module.Count().copies > copies + FOLLOWED_WITHIN, std::to_string(module.Count().copies - copies));
   module.rules(LiveRules::Format);
   app.Restart();
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("the change after it");
   expect_image("the change after it: the target waits", app.target, COLOR, LARGER, "the game still has command buffers from before");
   app.DropKept();
   app.Restart();
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("the change after it, without the command buffer");
   expect_all("the change after it, without the command buffer", LiveRules::Format);

   if (!modern)
   {
      app.in_secondaries = true;
      change("secondary command buffers", LiveRules::None);
      change("secondary command buffers, a format and a size", LiveRules::FormatAndSize);
      app.in_secondaries = false;
      app.Restart();
      app.Frames(1);
   }

   change("before the other queue", LiveRules::None);
   app.Frames(3 * 8); // The others' are destroyed some frames after the switch, as soon as the GPU is done with them
   Expect("the images the app's descriptor sets have", module.Count().switched == 2, std::to_string(module.Count().switched));
   app.WriteSets();
   app.Frames(3 * 8);
   app.ExpectFrames("sets written again");
   Expect("the images the app's descriptor sets had", module.Count().switched == 0, std::to_string(module.Count().switched));
   if (compute_queue != VK_NULL_HANDLE)
   {
      const Image elsewhere = CreateImage(COLOR);
      module.rules(LiveRules::Format);
      app.Restart();
      app.Frames(1);
      Run([&](VkCommandBuffer commands) { Transition(commands, elsewhere.image, VK_IMAGE_LAYOUT_UNDEFINED, LAYOUT); }, true);
      app.Frames(FOLLOWED_WITHIN);
      app.ExpectFrames("an image of another queue");
      expect_all("an image of another queue", LiveRules::Format);
      expect_image("an image of another queue: it waits", elsewhere, COLOR, SIZE, "another queue");
      Destroy(elsewhere);
   }
   else
      change("without another queue", LiveRules::Format);
   app.Restart();
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("the last frames");
}

// The game goes over to descriptors it writes to memory itself, which name its own images: they have to be in use again
void TestDescriptorsInMemory(const LiveModule& module, LiveApp& app)
{
   LiveImage state;
   Expect("descriptors in memory: the target before", module.image(app.target.image, &state) && state.format == VK_FORMAT_R16G16B16A16_SFLOAT);
   VkPhysicalDeviceDescriptorBufferPropertiesEXT properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_PROPERTIES_EXT};
   VkPhysicalDeviceProperties2 properties2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &properties};
   reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"))(physical_device, &properties2);
   const VkDescriptorImageInfo image = {VK_NULL_HANDLE, app.target.view, LAYOUT};
   const VkDescriptorGetInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT, .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .data = {.pSampledImage = &image}};
   std::vector<std::byte> descriptor(properties.sampledImageDescriptorSize);
   vkGetDescriptorEXT(device, &info, descriptor.size(), descriptor.data());
   app.Restart();
   app.Frames(FOLLOWED_WITHIN);
   app.ExpectFrames("descriptors in memory");
   Expect("descriptors in memory: the target is the app's", !module.image(app.target.image, &state), std::to_string(state.format));
}
} // namespace

int main(int argc, char** argv)
{
   setvbuf(stdout, nullptr, _IONBF, 0); // The last line says where it ended
   if (argc < 5)
      Fail("usage: nvidia|amd classic|modern <Luma's vulkan-1.dll> on|off|buffer", argc);
   modern = strcmp(argv[2], "modern") == 0;
   on_nvidia = strcmp(argv[1], "nvidia") == 0;
   upgraded = strcmp(argv[4], "on") == 0;
   upgraded_swapchain = strcmp(argv[4], "off") != 0;
   if (!LoadLibraryA(argv[3]))
      Fail("Luma's vulkan-1.dll", GetLastError());

   const bool chains = argc > 6 && strcmp(argv[5], "chains") == 0;
   const bool seeds = chains || (argc > 6 && strcmp(argv[5], "seeds") == 0);
   const bool dimensions = argc > 5 && strcmp(argv[5], "dimensions") == 0;
   const bool resources = blits_to_swapchain = argc > 6 && strcmp(argv[5], "resources") == 0;
   const bool live = argc > 5 && strcmp(argv[5], "live") == 0;
   const bool scaling = dimensions || resources || (argc > 5 && strcmp(argv[5], "scaling") == 0);
   const bool first_draw = argc > 5 && strcmp(argv[5], "first-draw") == 0;
   window = CreateAppWindow(L"Luma Vulkan upgrade test", WINDOW.width, WINDOW.height, SW_HIDE);
   std::vector<const char*> layers = {VALIDATION_LAYER};
   if ((upgraded && !first_draw) || scaling)
      layers.push_back("VK_LAYER_LUMA_refuse"); // For TestRefusals and TestScaling
   if (live)
      layers.insert(layers.begin(), "VK_LAYER_LUMA_refuse"); // Above the validation layer, for which a refused submit still runs
   imports_functions = !modern;
   CreateInstance("Upgrades", modern ? VK_API_VERSION_1_3 : VK_API_VERSION_1_0, &OnUpgradeMessage, layers);
   const VkDebugUtilsMessengerCreateInfoEXT warnings = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
      .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT,
      .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
      .pfnUserCallback = &OnUpgradeWarning};
   VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE; // As long as the instance
   Check(reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"))(instance, &warnings, nullptr, &messenger), "vkCreateDebugUtilsMessengerEXT");
   FindGpu(argv[1]);
   const uint32_t graphics_family = FindGraphicsFamily(), compute_family = FindComputeFamily();
   surface = CreateSurface(window, graphics_family);
   const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(graphics_family), GetQueueInfo(compute_family)};
   std::vector<const char*> device_extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   if (dimensions || resources || live)
      device_extensions.push_back(VK_KHR_BIND_MEMORY_2_EXTENSION_NAME); // Which has KEEPS_SIZE, in Vulkan 1.0
   if (modern)
      device_extensions.insert(device_extensions.end(), {VK_KHR_SWAPCHAIN_MUTABLE_FORMAT_EXTENSION_NAME, VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME});
   const auto has_option = [&](const char* name) { return std::any_of(argv + 5, argv + argc, [&](const char* option) { return strcmp(option, name) == 0; }); };
   for (int i = 6; first_draw && i < argc; i++)
   {
      if (strncmp(argv[i], "VK_", 3) == 0)
         device_extensions.push_back(argv[i]);
   }
   has_libraries = modern && !has_option("no-libraries") && HasExtension(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
   if (has_libraries)
      device_extensions.insert(device_extensions.end(), {VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME});
   has_host_copies = modern && !first_draw && HasExtension(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME);
   has_maintenance5 = modern && !first_draw && HasExtension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
   has_identifiers = modern && !first_draw && HasExtension(VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME);
   if (has_host_copies)
      device_extensions.push_back(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME);
   if (has_identifiers)
      device_extensions.push_back(VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME);
   if (has_maintenance5)
      device_extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
   const bool descriptor_buffers = chains || (live && modern);
   if (descriptor_buffers)
      device_extensions.push_back(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
   VkPhysicalDeviceHostImageCopyFeaturesEXT host_copy_features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT, .hostImageCopy = VK_TRUE};
   VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, .pNext = has_host_copies ? &host_copy_features : nullptr, .maintenance5 = VK_TRUE};
   // Behind other structures, which Luma has to copy to add its features to them
   VkPhysicalDeviceFeatures2 features2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = has_maintenance5 ? static_cast<void*>(&maintenance5_features) : maintenance5_features.pNext};
   VkPhysicalDeviceShaderModuleIdentifierFeaturesEXT identifier_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_MODULE_IDENTIFIER_FEATURES_EXT, .pNext = features2.pNext, .shaderModuleIdentifier = VK_TRUE};
   if (has_identifiers)
      features2.pNext = &identifier_features;
   VkPhysicalDeviceDescriptorBufferFeaturesEXT descriptor_buffer_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT, .pNext = features2.pNext, .descriptorBuffer = VK_TRUE};
   if (descriptor_buffers)
      features2.pNext = &descriptor_buffer_features;
   VkPhysicalDeviceVulkan12Features features12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &features2, .imagelessFramebuffer = VK_TRUE, .bufferDeviceAddress = descriptor_buffers || has_option("addresses")};
   VkPhysicalDeviceVulkan13Features features13 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &features12, .synchronization2 = VK_TRUE, .dynamicRendering = VK_TRUE, .maintenance4 = VK_TRUE};
   VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT library_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT, .pNext = &features13, .graphicsPipelineLibrary = VK_TRUE};
   VkPhysicalDeviceFeatures supported = {};
   vkGetPhysicalDeviceFeatures(physical_device, &supported);
   const VkPhysicalDeviceFeatures features = {.multiViewport = scaling, .shaderStorageImageExtendedFormats = VK_TRUE, .sparseBinding = supported.sparseBinding};
   features2.features.multiViewport = scaling;
   features2.features.shaderStorageImageExtendedFormats = VK_TRUE;
   features2.features.fragmentStoresAndAtomics = VK_TRUE;
   const VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = has_libraries ? static_cast<void*>(&library_features) : (modern ? &features13 : nullptr),
      .queueCreateInfoCount = compute_family == UINT32_MAX ? 1u : 2u,
      .pQueueCreateInfos = queue_infos,
      .enabledExtensionCount = uint32_t(device_extensions.size()),
      .ppEnabledExtensionNames = device_extensions.data(),
      .pEnabledFeatures = modern ? nullptr : &features};
   const auto print_step = [&](const char* step) {
      if (first_draw)
         printf("  step: %s\n", step);
   };
   print_step(has_libraries ? "the device, with pipeline libraries" : "the device, without pipeline libraries");
   for (const char* extension : device_extensions)
      print_step(extension);
   CreateDevice(device_info);
   print_step("the objects");
   if (modern)
   {
      VK_MODERN_FUNCTIONS(LOAD_DEVICE)
   }
   if (descriptor_buffers)
   {
      VK_DESCRIPTOR_BUFFER_FUNCTIONS(LOAD_DEVICE)
   }
   queue = GetQueue(graphics_family);
   pool = CreateCommandPool(graphics_family);
   if (compute_family != UINT32_MAX)
   {
      compute_queue = GetQueue(compute_family);
      compute_pool = CreateCommandPool(compute_family);
   }

   const VkDescriptorSetLayoutBinding bindings[] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
      {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(bindings);
   layout = CreatePipelineLayout({&set_layout, 1}, {VK_SHADER_STAGE_ALL, 0, sizeof(Push)});
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
   set = AllocateSet(CreateSetPool(1, SIZES), set_layout);
   results = CreateBuffer(BUFFER_SIZE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
   bytes = CreateBuffer(BUFFER_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   const VkDescriptorBufferInfo results_info = {results.buffer, 0, VK_WHOLE_SIZE};
   const VkWriteDescriptorSet write = {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &results_info};
   vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   read_pipeline = CreateCompute("ReadCS");
   add_pipeline = CreateCompute("AddCS");

   if (has_option("mistake")) // Harmless, and the layer must end the app at it
   {
      Run([&](VkCommandBuffer commands) {
         printf("the mistake\n");
         vkCmdFillBuffer(commands, bytes.buffer, 0, 0, 0);
         printf("recorded\n");
      });
      Fail("it was submitted", 0);
   }
   if (first_draw)
   {
      memset(bytes.data, 0, size_t(BUFFER_SIZE));
      traces_submits = true;
      if (has_option("swapchain"))
      {
         print_step("the swapchain");
         CreateSwapchain(VK_FORMAT_B8G8R8A8_UNORM);
      }
      print_step("the image, its first submit");
      const Image image = CreateImage(COLOR);
      print_step("the pipeline and the draw");
      DrawTo(image);
      print_step("the readback");
      ExpectColor("the first draw", image, Bright());
      printf("%d failures, %d validation errors\n", failures, validation_errors.load());
      fflush(stdout);
      TerminateProcess(GetCurrentProcess(), failures + validation_errors != 0);
   }

   // Before the images: their size is told by the swapchain's
   Swapchain swapchain = CreateSwapchain(VK_FORMAT_B8G8R8A8_UNORM);
   Present(swapchain, BRIGHT, seeds || live ? nullptr : "the swapchain", upgraded_swapchain);
   if (live)
   {
      LiveModule module;
      const auto load = [&](auto& function, const char* name) {
         function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(vulkan, name));
         if (!function)
            Fail(name, 0);
      };
      load(module.rules, "LumaLiveRules");
      load(module.image, "LumaLiveImage");
      load(module.count, "LumaLiveCount");
      load(module.set, "LumaSettingSet");
      LiveApp app(swapchain, set_layout);
      TestLive(module, app);
      WatchStdin();
      printf("%d failed\nready\n", failures);
      fflush(stdout);
      for (uint32_t i = 0; !quit; i++)
      {
         if (i % 40 == 0)
            app.Restart();
         app.Frame();
      }
      app.ExpectFrames("the frames after it");
      if (modern)
         TestDescriptorsInMemory(module, app);
      app.Destroy();
      Destroy(swapchain);
      DestroyDevice();
      printf("%d failures, %d validation errors\n", failures, validation_errors.load());
      printf(failures == 0 && validation_errors == 0 ? "PASSED\n" : "FAILED\n");
      fflush(stdout);
      ExitProcess(failures == 0 && validation_errors == 0 ? 0 : 1);
   }
   ChainFrame chain_frame;
   ScalingFrame scaling_frame;
   ScalingModule scaling_module;
   if (chains)
      chain_frame = TestChains(argv[6], swapchain, reinterpret_cast<TraceFunction>(GetProcAddress(vulkan, "LumaTrace")));
   else if (scaling)
   {
      const auto load = [&](auto& function, const char* name) {
         function = reinterpret_cast<std::remove_reference_t<decltype(function)>>(GetProcAddress(vulkan, name));
         if (!function)
            Fail(name, 0);
      };
      load(scaling_module.set, "LumaScalingSet");
      load(scaling_module.enable, "LumaScalingEnable");
      load(scaling_module.count, "LumaScalingCount");
      load(scaling_module.render, "LumaScalingRender");
      load(scaling_module.seeded, "LumaScalingSeeded");
      load(scaling_module.run_passes, "LumaScalingRunPasses");
      load(scaling_module.trace, "LumaTrace");
      scaling_frame = resources ? TestResources(scaling_module, strcmp(argv[6], "again") == 0, swapchain) : dimensions ? TestDimensions(scaling_module)
                                                                                                                       : TestScaling(scaling_module, swapchain);
   }
   else if (seeds)
      TestSeeds(strcmp(argv[6], "again") == 0, swapchain, vulkan);
   else
   {
      TestPasses();
      TestDepth();
      TestDepthStencil();
      TestCopies();
      TestResolves();
      TestStorage();
      TestRequests();
   }
   if (modern && !seeds && !scaling)
   {
      TestModern();
      if (has_libraries)
         TestLibraries();
      else
         SkipPart("pipeline libraries", true);
   }
   if (!seeds && !scaling)
      TestSecondaries();
   if (upgraded)
   {
      TestRefusals();
      TestSwapchainRefusals(swapchain);
   }

   Recreate(swapchain, {WINDOW.width / 2, WINDOW.height / 2}, VK_FORMAT_B8G8R8A8_UNORM);
   Present(swapchain, BRIGHT, seeds ? nullptr : "the swapchain of another size", upgraded_swapchain);
   if (modern && !seeds)
   {
      const VkFormat formats[] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB};
      const VkImageFormatListCreateInfo views = {.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, .viewFormatCount = 2, .pViewFormats = formats};
      Recreate(swapchain, WINDOW, VK_FORMAT_B8G8R8A8_UNORM, &views);
      Present(swapchain, BRIGHT, "a swapchain with sRGB views too", false);
   }
   // What UpgradeCheck.py reads: linear values with the sRGB one
   Recreate(swapchain, WINDOW, modern ? VK_FORMAT_B8G8R8A8_SRGB : VK_FORMAT_B8G8R8A8_UNORM);
   Present(swapchain, BRIGHT, seeds ? nullptr : "the last swapchain", upgraded_swapchain);

   WatchStdin();
   printf("%d failed\nready\n", failures);
   fflush(stdout);
   while (!quit)
   {
      PumpMessages();
      if (chains)
      {
         Run([&](VkCommandBuffer commands) {
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
            InRendering(commands, {GetAttachment(chain_frame.target)}, [&](VkCommandBuffer inside) { Draw(inside, chain_frame.pipeline); });
         });
      }
      if (scaling)
      {
         if (resources)
            scaling_module.OpenAt(scaling_frame.render, WINDOW);
         else
            scaling_module.Open();
         Run([&](VkCommandBuffer commands) {
            scaling_frame.target.In(commands, scaling_frame.area, [&](VkCommandBuffer inside) {
               vkCmdBindPipeline(inside, VK_PIPELINE_BIND_POINT_GRAPHICS, scaling_frame.pipeline);
               SetRects(inside, Rects::Dynamic);
               Draw(inside, VK_NULL_HANDLE, RED);
            });
         });
         scaling_module.Close();
      }
      Present(swapchain, {{1.25f, 0.5f, 0.25f, 1.f}});
   }
   if (scaling)
      Destroy(scaling_frame.target);
   if (resources)
      Destroy(scaling_frame.waiting);

   Destroy(swapchain);
   for (const Image& image : chain_frame.images)
      Destroy(image);
   for (const VkPipeline pipeline : {chain_frame.pipeline, scaling_frame.pipeline})
      vkDestroyPipeline(device, pipeline, nullptr);
   DestroyDevice(); // The validation layer names what's left, Luma's objects too
   printf("%d failures, %d validation errors\n", failures, validation_errors.load());
   printf(failures == 0 && validation_errors == 0 ? "PASSED\n" : "FAILED\n");
   fflush(stdout);
   ExitProcess(failures == 0 && validation_errors == 0 ? 0 : 1);
}
