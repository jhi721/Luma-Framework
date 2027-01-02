// A small Vulkan 1.0 "game" with a TAA for Luma's super resolution. Its scene moves by known motion vectors under a known jitter, and its TAA
// only scales the scene up. The test's module (Main.cpp) gives that draw to an upscaler: the output is compared with the scene drawn at the
// output's size with 64 samples, and must be nearer to it than the game's own. What the game draws after it in the same pass proves that its
// state came back.
// Usage: VulkanSrTest.exe nvidia|amd <the provider it must get, or None> <the module's vulkan-1.dll> [validate]. Presents the last step until
// its stdin closes.
// With LUMA_TEST_DYNAMIC it only does the runs of DynamicTest.hpp.
// With LUMA_TEST_MEASURE it measures the upscalers against each other instead, at the size of that index.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include <Windows.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "DynamicTest.hpp"
#include "Frames.hpp"
#include "Steps.hpp"

namespace {
constexpr VkFormat SRGB_FORMAT = VK_FORMAT_R8G8B8A8_SRGB;
constexpr VkFormat COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT, MOTION_FORMAT = VK_FORMAT_R16G16_SFLOAT, DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT_S8_UINT, PLAIN_DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT;
constexpr float GUARD = 0.25f; // In the other mips and layers of a nested image
constexpr uint32_t FRAMES_IN_FLIGHT = 2;
constexpr int PRESENT_EVERY = 8; // The display's rate would be most of the test's time
constexpr float SRGB_BRIGHTNESS = 1.f / 16.f; // The scene fits
constexpr double SRGB_ERROR = 0.004; // What its 8 bits add
constexpr double OWN_ERROR = 0.0589, OWN_ERROR_RANGE = 0.004; // Of the game's own upscaling from 640x360 to 1280x720, and where the other steps' scenes are. The upscalers' stay below.
constexpr double MIN_OWN_ERROR = 0.03; // Of other sizes

DECLARE(vkCmdWriteTimestamp)

struct Push
{
   float size[2];
   float jitter[2];
   float time;
   float cut;
   float brightness;
   float unused;
   std::array<float, 4> marker;
};

VkBool32 VKAPI_CALL OnSrMessage(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   // NGX makes its images in the wrong layout, once
   if (data->pMessageIdName && strcmp(data->pMessageIdName, "VUID-VkImageMemoryBarrier-oldLayout-01197") == 0 && strstr(data->pMessage, "[nv.ngx.dlss."))
      return VK_FALSE;
   // FSR 4's shaders write three components to RGBA16F images: its color, its history and the output, whose alpha is then the driver's choice
   if (data->pMessageIdName && strcmp(data->pMessageIdName, "VUID-vkCmdDispatch-OpImageWrite-08795") == 0 &&
      std::ranges::any_of(std::array{"\"rw_reprojected_color\"", "\"rw_history_color\"", "\"rw_mlsr_output_color\""}, [&](const char* name) { return strstr(data->pMessage, name) != nullptr; }))
      return VK_FALSE;
   ReportValidationError(*data, data->pMessage);
   return VK_FALSE;
}

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   uint32_t level = 0; // The view's mip, and its layer
};

// Between any two uses
void Move(VkCommandBuffer commands, VkImage image, const VkImageSubresourceRange& range, VkImageLayout from, VkImageLayout to)
{
   const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
      .oldLayout = from,
      .newLayout = to,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = image,
      .subresourceRange = range};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// `families`: of the queues that use it, for more than one. `nested`: the second mip of the second layer of one twice as large.
Image CreateImage(Size size, VkFormat format, VkImageUsageFlags usage, std::span<const uint32_t> families = {}, bool nested = false)
{
   const VkImageAspectFlags aspects = format == DEPTH_FORMAT ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : (format == PLAIN_DEPTH_FORMAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT);
   VkImageCreateInfo info = GetImageInfo(size.width, size.height, format, usage | VK_IMAGE_USAGE_SAMPLED_BIT);
   if (!families.empty())
   {
      info.sharingMode = VK_SHARING_MODE_CONCURRENT;
      info.queueFamilyIndexCount = uint32_t(families.size());
      info.pQueueFamilyIndices = families.data();
   }
   if (nested)
   {
      info.extent = {size.width * 2, size.height * 2, 1};
      info.mipLevels = info.arrayLayers = 2;
      info.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT; // For GUARD
   }
   const VkImage image = CreateBoundImage(info);
   if (!nested)
      return {.image = image, .view = CreateView(image, format, aspects)};
   const VkImageViewCreateInfo view = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format, .subresourceRange = {aspects, 1, 1, 1, 1}};
   return {.image = image, .view = CREATE(ImageView, view), .level = 1};
}

// Which shaders can write as UNORM, and the game draws to as sRGB
Image CreateSrgbTarget(Size size)
{
   VkImageCreateInfo info = GetImageInfo(size.width, size.height, VK_FORMAT_R8G8B8A8_UNORM,
      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
   info.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
   const VkImage image = CreateBoundImage(info);
   constexpr VkImageViewUsageCreateInfo USAGE = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
   const VkImageViewCreateInfo view = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &USAGE, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = SRGB_FORMAT, .subresourceRange = COLOR_RANGE};
   return {.image = image, .view = CREATE(ImageView, view)};
}

VkRenderPass CreateRenderPass(const std::vector<VkFormat>& formats, VkFormat depth = VK_FORMAT_UNDEFINED)
{
   std::vector<VkAttachmentDescription> attachments;
   std::vector<VkAttachmentReference> references;
   for (const VkFormat format : formats)
   {
      references.push_back({uint32_t(attachments.size()), VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
      attachments.push_back({.format = format,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
   }
   const VkAttachmentReference depth_reference = {uint32_t(attachments.size()), VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   if (depth)
      attachments.push_back({.format = depth,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL});
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = uint32_t(references.size()),
      .pColorAttachments = references.data(),
      .pDepthStencilAttachment = depth ? &depth_reference : nullptr};
   constexpr VkPipelineStageFlags OUTPUT = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   constexpr VkAccessFlags WRITE = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   constexpr VkAccessFlags READ = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
   const VkSubpassDependency dependencies[] = {{VK_SUBPASS_EXTERNAL, 0, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, OUTPUT, VK_ACCESS_MEMORY_WRITE_BIT, READ | WRITE, 0},
      {0, VK_SUBPASS_EXTERNAL, OUTPUT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, WRITE, VK_ACCESS_MEMORY_READ_BIT, 0}};
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = uint32_t(attachments.size()),
      .pAttachments = attachments.data(),
      .subpassCount = 1,
      .pSubpasses = &subpass,
      .dependencyCount = 2,
      .pDependencies = dependencies};
   return CREATE(RenderPass, info);
}

VkPipeline CreatePipeline(VkPipelineLayout layout, VkRenderPass pass, uint32_t colors, bool depth, const char* pixel)
{
   static const VkShaderModule vertex = LoadShader("FullscreenVS");
   GraphicsPipelineState state(layout, pass, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "FullscreenVS"), GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader(pixel), pixel));
   state.depth_stencil.depthTestEnable = state.depth_stencil.depthWriteEnable = depth;
   state.depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
   state.blend.attachmentCount = colors;
   return state.Create();
}

// After the copies to a buffer
void MakeVisibleToHost(VkCommandBuffer commands)
{
   const VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
}

void ReadBack(VkCommandBuffer commands, const Image& image, Size size, const Buffer& buffer)
{
   Move(commands, image.image, {VK_IMAGE_ASPECT_COLOR_BIT, image.level, 1, image.level, 1}, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, image.level, image.level, 1}, .imageExtent = {size.width, size.height, 1}};
   vkCmdCopyImageToBuffer(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.buffer, 1, &copy);
   MakeVisibleToHost(commands);
}

// Of a nested image, which nothing uses: the first layer's mips and the second one's first
constexpr VkImageSubresourceLayers UNUSED[] = {{0, 0, 0, 1}, {0, 1, 0, 1}, {0, 0, 1, 1}};

// All of a nested image, before its first use
void FillGuards(VkCommandBuffer commands, const Image& image, bool is_depth)
{
   const VkImageSubresourceRange range = {VkImageAspectFlags(is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 2, 0, 2};
   Move(commands, image.image, range, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   constexpr VkClearColorValue COLOR = {.float32 = {GUARD, GUARD, GUARD, GUARD}};
   constexpr VkClearDepthStencilValue DEPTH = {GUARD, 1};
   if (is_depth)
      vkCmdClearDepthStencilImage(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &DEPTH, 1, &range);
   else
      vkCmdClearColorImage(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &COLOR, 1, &range);
   Move(commands, image.image, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

// `size`: of the used part. The bytes written to the buffer.
VkDeviceSize ReadGuards(VkCommandBuffer commands, const Image& image, Size size, VkDeviceSize texel, bool is_depth, const Buffer& buffer)
{
   VkDeviceSize offset = 0;
   for (VkImageSubresourceLayers part : UNUSED)
   {
      const VkImageAspectFlags aspects = is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
      // From where it was left: the validation layer says when it's elsewhere
      Move(commands, image.image, {aspects, part.mipLevel, 1, part.baseArrayLayer, 1}, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      part.aspectMask = is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
      const VkExtent3D extent = {size.width * 2 >> part.mipLevel, size.height * 2 >> part.mipLevel, 1};
      const VkBufferImageCopy copy = {.bufferOffset = offset, .imageSubresource = part, .imageExtent = extent};
      vkCmdCopyImageToBuffer(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer.buffer, 1, &copy);
      offset += extent.width * extent.height * texel;
   }
   MakeVisibleToHost(commands);
   return offset;
}

size_t CountChangedGuards(const Buffer& buffer, VkDeviceSize bytes, bool is_depth)
{
   if (is_depth)
      return size_t(std::ranges::count_if(std::span(reinterpret_cast<const float*>(buffer.data), bytes / sizeof(float)), [](float value) { return value != GUARD; }));
   return size_t(std::ranges::count_if(std::span(reinterpret_cast<const uint16_t*>(buffer.data), bytes / sizeof(uint16_t)), [half = XMConvertFloatToHalf(GUARD)](uint16_t value) { return value != half; }));
}

// The sRGB image that was read back, as the others are
void Decode(const Buffer& image, Size size)
{
   const auto* codes = reinterpret_cast<const uint8_t*>(image.data);
   auto* halves = reinterpret_cast<uint16_t*>(image.data);
   std::array<uint16_t, 256> decoded;
   for (size_t code = 0; code < decoded.size(); code++)
   {
      const float value = float(code) / 255.f;
      decoded[code] = XMConvertFloatToHalf(value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f));
   }
   // From the end: the halves are twice as large, in the same memory
   for (size_t i = size_t(size.width) * size.height * 4; i-- > 0;)
      halves[i] = i % 4 == 3 ? XMConvertFloatToHalf(float(codes[i]) / 255.f) : decoded[codes[i]];
}

// As the eye would see their differences: x / (1 + x)
std::vector<float> Compress(const Buffer& image, Size size, float brightness = 1.f)
{
   const auto* halves = reinterpret_cast<const uint16_t*>(image.data);
   std::vector<float> values(size_t(size.width) * size.height * 4);
   for (size_t i = 0; i < values.size(); i++)
   {
      const float value = XMConvertHalfToFloat(halves[i]) / (i % 4 == 3 ? 1.f : brightness);
      values[i] = value / (1.f + value);
   }
   return values;
}

// How many texels outside `size` aren't as the game's pass cleared them
size_t CountOutside(const Buffer& image, Size size, Size whole)
{
   const auto* texels = reinterpret_cast<const uint64_t*>(image.data);
   size_t count = 0;
   for (uint32_t y = 0; y < whole.height; y++)
   {
      for (uint32_t x = 0; x < whole.width; x++)
         count += (x >= size.width || y >= size.height) && texels[size_t(y) * whole.width + x] != 0;
   }
   return count;
}

// For AMD's D3D12 library of FSR 4, the helper's. On NVIDIA one frame in several hundred gets other values in its last 28 columns, from the same inputs and
// with nothing else on the GPU: a race in its own command list. Its history spreads them by some 50 columns a frame, so what the image depends on is seen
// before they reach the left half. Its Vulkan library has always given the same image.
constexpr int EARLY_FRAMES = 4;

std::vector<float> GetLeftHalf(std::vector<float> values, Size size)
{
   for (size_t i = 0; i < values.size(); i++)
   {
      if (i / 4 % size.width >= size.width / 2)
         values[i] = 0.f;
   }
   return values;
}

// The mean difference, of the first's mean
double GetDifference(const std::vector<float>& first, const std::vector<float>& second)
{
   double difference = 0., sum = 0.;
   for (size_t i = 0; i < first.size(); i++)
   {
      difference += std::abs(first[i] - second[i]);
      sum += first[i];
   }
   return difference / sum;
}

enum class Kind
{
   Usual,
   PlainDepth, // Without a stencil
   Nested, // All of them are parts of larger ones
};

// The game's images at a render and an output size
struct Targets
{
   Size render, output;
   Size whole; // Of the image the output is in
   Image color, motion, depth, resolved, reference;
   VkRenderPass scene_pass = VK_NULL_HANDLE;
   VkPipeline scene_pipeline = VK_NULL_HANDLE;
   VkRenderPass pass = VK_NULL_HANDLE; // Of the TAA, null when it's a dispatch
   VkPipeline taa_pipeline = VK_NULL_HANDLE, marker_pipeline = VK_NULL_HANDLE;
   VkFramebuffer scene = VK_NULL_HANDLE, taa = VK_NULL_HANDLE, truth = VK_NULL_HANDLE;
   VkDescriptorSet set = VK_NULL_HANDLE;
};

struct Frame
{
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   VkSemaphore acquired = VK_NULL_HANDLE;
   // Of a TAA on the compute queue, and what follows it
   VkCommandBuffer compute = VK_NULL_HANDLE, after = VK_NULL_HANDLE;
   VkSemaphore drawn = VK_NULL_HANDLE, computed = VK_NULL_HANDLE;
};

} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: nvidia|amd <provider> <the module's vulkan-1.dll> [validate]", argc);
   const std::string provider = argv[2];
   const bool upscales = provider != "None";
   const bool validate = argc > 4 && strcmp(argv[4], "validate") == 0;
   const bool measures = HasVariable("LUMA_TEST_MEASURE");
   const HMODULE luma = LoadLibraryA(argv[3]);
   if (!luma)
      Fail("the module's vulkan-1.dll", GetLastError());
   const auto is_ready = reinterpret_cast<bool (*)()>(GetProcAddress(luma, "LumaSrTestReady"));
   const auto set_step = reinterpret_cast<void (*)(int, int)>(GetProcAddress(luma, "LumaSrTestStep"));
   const auto set_frame = reinterpret_cast<void (*)(float, float, bool, uint32_t, uint32_t)>(GetProcAddress(luma, "LumaSrTestFrame"));
   const auto get_errors = reinterpret_cast<const char* (*)(const char*)>(GetProcAddress(luma, "LumaSrTestErrors"));
   const auto get_provider = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaSrTestProvider"));
   const auto get_status = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaSrTestStatus"));
   const auto is_preparing = reinterpret_cast<bool (*)()>(GetProcAddress(luma, "LumaSrTestPreparing"));
   if (!is_ready || !set_step || !set_frame || !get_errors || !get_provider || !get_status || !is_preparing)
      Fail("the module isn't this test's", 0);

   CreateInstance("Luma SR test", VK_API_VERSION_1_0, validate ? &OnSrMessage : nullptr);
   if (HasVariable("LUMA_TEST_NO_SEPARATE_LAYOUTS"))
      reinterpret_cast<void (*)(VkInstance)>(GetProcAddress(luma, "LumaSrTestHideSeparateLayouts"))(instance);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan SR test", 160, 90)};
   SetWindowPos(swapchain.window, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
   swapchain.surface = CreateSurface(swapchain.window, family);
   const std::array families = {family, FindComputeFamily()};
   const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(families[0]), GetQueueInfo(families[1])};
   constexpr const char* EXTENSIONS[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_KHR_MAINTENANCE_2_EXTENSION_NAME};
   // What Luma TAA needs, of a game whose device Luma leaves alone
   const VkBool32 has_storage = HasVariable("LUMA_TEST_GAME_DEVICE");
   const VkPhysicalDeviceFeatures features = {.shaderStorageImageReadWithoutFormat = has_storage, .shaderStorageImageWriteWithoutFormat = has_storage};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = uint32_t(std::size(queue_infos)),
      .pQueueCreateInfos = queue_infos,
      .enabledExtensionCount = uint32_t(std::size(EXTENSIONS)),
      .ppEnabledExtensionNames = EXTENSIONS,
      .pEnabledFeatures = &features});
   const VkQueue queue = GetQueue(family), compute_queue = GetQueue(families[1]);

   const VkCommandPool pool = CreateCommandPool(family), compute_pool = CreateCommandPool(families[1]);
   std::array<Frame, FRAMES_IN_FLIGHT> frames;
   for (Frame& frame : frames)
      frame = {.commands = AllocateCommands(pool), .fence = CreateFence(VK_FENCE_CREATE_SIGNALED_BIT), .acquired = CreateSemaphoreObject(), .compute = AllocateCommands(compute_pool), .after = AllocateCommands(pool), .drawn = CreateSemaphoreObject(), .computed = CreateSemaphoreObject()};

   // One layout for every draw: the game sets its state once per pass
   constexpr VkSamplerCreateInfo SAMPLER_INFO = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   const VkSampler sampler = CREATE(Sampler, SAMPLER_INFO);
   constexpr VkShaderStageFlags STAGES = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {
      {0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, STAGES}, {1, VK_DESCRIPTOR_TYPE_SAMPLER, 1, STAGES}, {2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(BINDINGS);
   const VkPipelineLayout layout = CreatePipelineLayout({&set_layout, 1}, {STAGES, 0, sizeof(Push)});
   constexpr VkDescriptorPoolSize POOL_SIZES[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16}, {VK_DESCRIPTOR_TYPE_SAMPLER, 16}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 16}};
   const VkDescriptorPool descriptor_pool = CreateSetPool(16, POOL_SIZES);
   constexpr VkQueryPoolCreateInfo QUERY_INFO = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
   const VkQueryPool queries = CREATE(QueryPool, QUERY_INFO);

   const VkRenderPass scene_pass = CreateRenderPass({COLOR_FORMAT, MOTION_FORMAT}, DEPTH_FORMAT), plain_scene_pass = CreateRenderPass({COLOR_FORMAT, MOTION_FORMAT}, PLAIN_DEPTH_FORMAT),
                      output_pass = CreateRenderPass({COLOR_FORMAT}), srgb_pass = CreateRenderPass({SRGB_FORMAT});
   const VkPipeline scene_pipeline = CreatePipeline(layout, scene_pass, 2, true, "ScenePS"), plain_scene_pipeline = CreatePipeline(layout, plain_scene_pass, 2, true, "ScenePS"), reference_pipeline = CreatePipeline(layout, output_pass, 1, false, "ReferencePS"),
                    taa_pipeline = CreatePipeline(layout, output_pass, 1, false, "TaaPS"), marker_pipeline = CreatePipeline(layout, output_pass, 1, false, "MarkerPS"),
                    srgb_taa_pipeline = CreatePipeline(layout, srgb_pass, 1, false, "TaaPS"), srgb_marker_pipeline = CreatePipeline(layout, srgb_pass, 1, false, "MarkerPS"),
                    compute_taa_pipeline = CreateComputePipeline(layout, LoadShader("TaaCS"), "TaaCS"), compute_marker_pipeline = CreateComputePipeline(layout, LoadShader("MarkerCS"), "MarkerCS");

   // Whose TAA is a pass to a view of `format`, or a dispatch without one
   const auto create_targets = [&](Size render, Size output, VkImageUsageFlags usage, Size whole, VkFormat format = COLOR_FORMAT, Kind kind = Kind::Usual) {
      constexpr VkImageUsageFlags TARGET = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
      const bool dispatches = format == VK_FORMAT_UNDEFINED, is_srgb = format == SRGB_FORMAT, plain = kind == Kind::PlainDepth, nested = kind == Kind::Nested;
      const std::span<const uint32_t> users = dispatches ? std::span<const uint32_t>(families) : std::span<const uint32_t>();
      Targets targets = {.render = render,
         .output = output,
         .whole = whole,
         .color = CreateImage(render, COLOR_FORMAT, TARGET, users, nested),
         .motion = CreateImage(render, MOTION_FORMAT, TARGET, users, nested),
         .depth = CreateImage(render, plain ? PLAIN_DEPTH_FORMAT : DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, users, nested),
         .resolved = is_srgb ? CreateSrgbTarget(whole) : CreateImage(whole, COLOR_FORMAT, (dispatches ? 0 : TARGET) | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | usage, users, nested),
         .reference = CreateImage(output, COLOR_FORMAT, TARGET | VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
         .scene_pass = plain ? plain_scene_pass : scene_pass,
         .scene_pipeline = plain ? plain_scene_pipeline : scene_pipeline,
         .pass = dispatches ? VK_NULL_HANDLE : (is_srgb ? srgb_pass : output_pass),
         .taa_pipeline = dispatches ? compute_taa_pipeline : (is_srgb ? srgb_taa_pipeline : taa_pipeline),
         .marker_pipeline = dispatches ? compute_marker_pipeline : (is_srgb ? srgb_marker_pipeline : marker_pipeline)};
      targets.scene = CreateFramebuffer(targets.scene_pass, render.width, render.height, std::array{targets.color.view, targets.motion.view, targets.depth.view});
      if (!dispatches)
         targets.taa = CreateFramebuffer(targets.pass, whole.width, whole.height, {&targets.resolved.view, 1});
      targets.truth = CreateFramebuffer(output_pass, output.width, output.height, {&targets.reference.view, 1});
      targets.set = AllocateSet(descriptor_pool, set_layout);
      const VkDescriptorImageInfo image_info = {.imageView = targets.color.view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, sampler_info = {.sampler = sampler},
                                  output_info = {.imageView = targets.resolved.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
      const VkWriteDescriptorSet writes[] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                                .dstSet = targets.set,
                                                .dstBinding = 0,
                                                .descriptorCount = 1,
                                                .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                                .pImageInfo = &image_info},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = targets.set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &sampler_info},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = targets.set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &output_info}};
      vkUpdateDescriptorSets(device, dispatches ? 3 : 2, writes, 0, nullptr);
      return targets;
   };
   constexpr Size SMALL = {640, 360}, MIDDLE = {960, 540}, LARGE = {1280, 720};
   Size swapchain_size = LARGE;
   swapchain.Create(LARGE.width, LARGE.height);
   // Shaders can write the first two's outputs, but NGX also clears them: only `stored` can be written in place
   constexpr VkImageUsageFlags STORAGE = VK_IMAGE_USAGE_STORAGE_BIT;
   const Targets stored = create_targets(SMALL, LARGE, STORAGE | VK_IMAGE_USAGE_TRANSFER_DST_BIT, LARGE), native = create_targets(MIDDLE, MIDDLE, STORAGE, MIDDLE),
                 upscaled = create_targets(SMALL, LARGE, 0, LARGE), quality = create_targets(SMALL, MIDDLE, 0, MIDDLE), dynamic = create_targets(MIDDLE, LARGE, 0, LARGE),
                 region = create_targets(SMALL, MIDDLE, 0, LARGE), srgb = create_targets(SMALL, LARGE, 0, LARGE, SRGB_FORMAT),
                 dispatched = create_targets(SMALL, LARGE, STORAGE, LARGE, VK_FORMAT_UNDEFINED), plain = create_targets(SMALL, LARGE, 0, LARGE, COLOR_FORMAT, Kind::PlainDepth),
                 nested = create_targets(SMALL, LARGE, STORAGE | VK_IMAGE_USAGE_TRANSFER_DST_BIT, LARGE, COLOR_FORMAT, Kind::Nested);
   const auto get_targets = [&](Step step) -> const Targets& {
      switch (step)
      {
      case Step::Storage:
      case Step::Release: return stored;
      case Step::Quality: return quality;
      case Step::Native: return native;
      case Step::Dynamic: return dynamic;
      case Step::Region: return region;
      case Step::Srgb: return srgb;
      case Step::Compute: return dispatched;
      case Step::PlainDepth: return plain;
      case Step::Nested: return nested;
      default: return upscaled;
      }
   };
   const VkDeviceSize readback_size = (measures ? VkDeviceSize(3840) * 2160 : VkDeviceSize(LARGE.width) * LARGE.height) * 8;
   const Buffer output_readback = CreateBuffer(readback_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true), reference_readback = CreateBuffer(readback_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true);
   constexpr VkQueryPoolCreateInfo TIMES_INFO = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   LOAD_DEVICE(vkCmdWriteTimestamp)
   const VkQueryPool times = measures ? CREATE(QueryPool, TIMES_INFO) : VK_NULL_HANDLE;

   const VkFence submitted = CreateFence(VK_FENCE_CREATE_SIGNALED_BIT);
   const auto run_once = [&](auto&& record) {
      WaitAndReset(submitted);
      Begin(frames[0].commands);
      record(frames[0].commands);
      End(frames[0].commands);
      Submit(queue, frames[0].commands, VK_NULL_HANDLE, VK_NULL_HANDLE, submitted);
      Wait(submitted);
   };
   run_once([&](VkCommandBuffer commands) {
      for (const Image& image : {nested.color, nested.motion, nested.resolved})
         FillGuards(commands, image, false);
      FillGuards(commands, nested.depth, true);
   });
   int frame_index = 0;
   float cut = 0.f, brightness = 1.f;

   struct
   {
      ULONGLONG time = 0;
      const char* name = "none";
   } slowest; // Of the frames' parts, since it was reset

   Size dynamic_size = {}; // The next frame's render resolution, over the targets'
   bool drops = false; // The next frame is recorded and never submitted
   // `last`: with the reference, read back
   const auto draw_frame = [&](const Targets& targets, bool present, bool last, bool reset, bool query) {
      PumpMessages();
      const Frame& frame = frames[frame_index % FRAMES_IN_FLIGHT];
      ULONGLONG part_start = GetTickCount64();
      const auto end_part = [&](const char* name) {
         const ULONGLONG now = GetTickCount64();
         if (const ULONGLONG time = now - std::exchange(part_start, now); time > slowest.time)
            slowest = {time, name};
      };
      Wait(frame.fence);
      if (!drops)
         Check(vkResetFences(device, 1, &frame.fence), "vkResetFences");
      end_part("the wait for the GPU");
      const uint32_t index = present ? swapchain.Acquire(frame.acquired) : 0;
      end_part("vkAcquireNextImageKHR");
      const int phase = frame_index % 32 + 1;
      const float jitter_x = Halton(phase, 2) - 0.5f, jitter_y = Halton(phase, 3) - 0.5f;
      const float time = float(frame_index % 64); // It starts again before the box leaves
      const bool restarts = frame_index % 64 == 0;
      // Dynamic resolution: another one every 4 frames, up to the images'
      const uint32_t part = uint32_t(frame_index / 4) % 5;
      const Size render = &targets == &dynamic ? Size{SMALL.width + part * 80, SMALL.height + part * 45} : (dynamic_size.width != 0 ? dynamic_size : targets.render);
      set_frame(jitter_x, jitter_y, reset || restarts, render.width, render.height);
      frame_index++;

      VkCommandBuffer commands = frame.commands;
      Begin(commands);
      const auto set_constants = [&](Size size, bool jittered) {
         const Push push = {.size = {float(size.width), float(size.height)}, .jitter = {jittered ? jitter_x : 0.f, jittered ? jitter_y : 0.f}, .time = time, .cut = cut, .brightness = brightness, .marker = MARKER};
         vkCmdPushConstants(commands, layout, STAGES, 0, sizeof(push), &push);
      };
      if (query)
         vkCmdResetQueryPool(commands, queries, 0, 1);
      const auto begin_pass = [&](VkRenderPass pass, VkFramebuffer framebuffer, VkPipeline pipeline, Size whole, Size size, bool jittered) {
         constexpr VkClearValue CLEARS[3] = {};
         const VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = pass,
            .framebuffer = framebuffer,
            .renderArea = {{0, 0}, {whole.width, whole.height}},
            .clearValueCount = 3,
            .pClearValues = CLEARS};
         vkCmdBeginRenderPass(commands, &info, VK_SUBPASS_CONTENTS_INLINE);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
         const VkViewport viewport = {0.f, 0.f, float(size.width), float(size.height), 0.f, 1.f};
         const VkRect2D scissor = {{0, 0}, {size.width, size.height}};
         vkCmdSetViewport(commands, 0, 1, &viewport);
         vkCmdSetScissor(commands, 0, 1, &scissor);
         set_constants(size, jittered);
      };
      begin_pass(targets.scene_pass, targets.scene, targets.scene_pipeline, targets.render, render, true);
      vkCmdDraw(commands, 3, 1, 0, 0);
      vkCmdEndRenderPass(commands);
      if (last)
      {
         begin_pass(output_pass, targets.truth, reference_pipeline, targets.output, targets.output, false);
         vkCmdDraw(commands, 3, 1, 0, 0);
         vkCmdEndRenderPass(commands);
         ReadBack(commands, targets.reference, targets.output, reference_readback);
      }
      VkSemaphore acquired = present ? frame.acquired : VK_NULL_HANDLE;
      if (!targets.pass)
      {
         End(commands);
         Submit(queue, commands, acquired, frame.drawn, VK_NULL_HANDLE);
         commands = frame.compute;
         Begin(commands);
         Transition(commands, targets.resolved.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, targets.taa_pipeline);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &targets.set, 0, nullptr);
         set_constants(targets.output, false);
         vkCmdDispatch(commands, (targets.output.width + 7) / 8, (targets.output.height + 7) / 8, 1);
         Transition(commands, targets.resolved.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, targets.marker_pipeline);
         vkCmdDispatch(commands, MARKER_SIZE / 8, MARKER_SIZE / 8, 1);
         Transition(commands, targets.resolved.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
         End(commands);
         Submit(compute_queue, commands, frame.drawn, frame.computed, VK_NULL_HANDLE);
         commands = frame.after;
         acquired = frame.computed;
         Begin(commands);
      }
      else
      {
         if (times)
         {
            vkCmdResetQueryPool(commands, times, 0, 2);
            vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, times, 0);
         }
         begin_pass(targets.pass, targets.taa, targets.taa_pipeline, targets.whole, targets.output, false);
         vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &targets.set, 0, nullptr);
         if (query)
            vkCmdBeginQuery(commands, queries, 0, 0);
         // XeSS submits on this queue when Luma initializes it in the draw, one of a step's first two: the validation layer tells when two threads use
         // it at once. Each submit is waited for: the layer's list of those that weren't grows, until its lock leaves the draw no time.
         std::jthread submitting;
         if (provider == "XeSS" && frame_index <= 2)
         {
            submitting = std::jthread([&](std::stop_token stop) {
               while (!stop.stop_requested())
               {
                  WaitAndReset(submitted);
                  Check(vkQueueSubmit(queue, 0, nullptr, submitted), "vkQueueSubmit");
               }
            });
         }
         vkCmdDraw(commands, 3, 1, 0, 0);
         submitting = {};
         if (query)
            vkCmdEndQuery(commands, queries, 0);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, targets.marker_pipeline);
         constexpr VkRect2D MARKER_AREA = {{0, 0}, {MARKER_SIZE, MARKER_SIZE}};
         vkCmdSetScissor(commands, 0, 1, &MARKER_AREA);
         vkCmdDraw(commands, 3, 1, 0, 0);
         vkCmdEndRenderPass(commands);
         if (times)
            vkCmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, times, 1);
      }
      if (last)
         ReadBack(commands, targets.resolved, targets.whole, output_readback);
      if (present)
         ClearForPresent(commands, swapchain.images[index]);
      End(commands);
      end_part("the recording");
      if (drops)
         return;
      const VkSemaphore rendered = present ? swapchain.rendered[index] : VK_NULL_HANDLE;
      Submit(queue, commands, acquired, rendered, frame.fence);
      end_part("vkQueueSubmit");
      if (last)
         Wait(frame.fence);
      end_part("the wait for the last frame");
      if (present)
         Present(queue, swapchain.handle, index, rendered);
      end_part("vkQueuePresentKHR");
   };

   WatchStdin();

   constexpr const char* NAMES[] = {"Luma off", "no provider", "640x360 to 1280x720", "into a storage image", "images given twice", "960x540 after a resize", "native resolution", "providers switched", "a provider released", "a cut", "a dropped command buffer", "an exposure", "another exposure",
      "a reactive mask", "a transparency mask", "sharpening", "a pre-exposure", "auto exposure", "no exposure", "a dynamic resolution", "an output in a larger target", "an sRGB target", "a dispatch on the compute queue", "a depth without stencil", "images in mips and layers", "a mask of another format", "refused images", "an occlusion query", "1280x720 again"};
   static_assert(std::size(NAMES) == size_t(Step::Count));
   // FSR refuses the outputs that are 1280 wide, or all of its draws, and the run's provider takes over at the present after its first draw
   char refusing[16] = {};
   const bool fsr_refuses = GetEnvironmentVariableA("LUMA_TEST_REFUSING", refusing, DWORD(std::size(refusing))) != 0;
   const bool fsr_never_draws = strcmp(refusing, "execution") == 0;
   const uint64_t start = GetTickCount64();
   char helper[32] = {};
   const bool tests_helper = GetEnvironmentVariableA("LUMA_TEST_HELPER", helper, DWORD(std::size(helper))) != 0;
   if (tests_helper)
      PrepareHelperFiles();
   set_step(int(Step::Off), 0);
   while (!is_ready() && GetTickCount64() - start < 30000)
      draw_frame(upscaled, true, false, false, false);
   Report(is_ready(), "the module's shaders and providers");
   const auto choose = reinterpret_cast<void (*)(const char*, int)>(GetProcAddress(luma, "LumaSrTestChoose"));
   if (measures)
   {
      const auto draw = [&](const Targets& targets, bool presents, bool reads) {
         draw_frame(targets, presents, reads, false, false);
         Wait(frames[(frame_index - 1) % FRAMES_IN_FLIGHT].fence);
         std::array<uint64_t, 2> ticks = {};
         Check(vkGetQueryPoolResults(device, times, 0, 2, sizeof(ticks), ticks.data(), sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
         return ticks[1] - ticks[0];
      };
      // One each: NGX keeps what it had for the sizes before
      constexpr std::pair<Size, Size> SIZES[] = {{{960, 540}, {1920, 1080}}, {{1280, 720}, {2560, 1440}}, {{1920, 1080}, {3840, 2160}}, {{1280, 720}, {3840, 2160}}};
      char size[4] = {};
      GetEnvironmentVariableA("LUMA_TEST_MEASURE", size, DWORD(std::size(size)));
      const auto& [render, output] = SIZES[size_t(std::atoi(size)) % std::size(SIZES)];
      const Targets targets = create_targets(render, output, 0, output);
      swapchain.Create(output.width, output.height);
      MeasureUpscalers(render, output, choose, set_step, get_provider, output_readback, reference_readback, frame_index, [&](bool presents, bool reads) { return draw(targets, presents, reads); });
      DestroyDevice(swapchain.handle);
      EndApp();
   }
   if (HasVariable("LUMA_TEST_DYNAMIC"))
   {
      const Targets whole = create_targets(LARGE, LARGE, 0, LARGE);
      const DynamicTestApp app = {.choose = choose,
         .set_step = set_step,
         .set_dynamic = reinterpret_cast<decltype(DynamicTestApp::set_dynamic)>(GetProcAddress(luma, "LumaSrTestDynamic")),
         .get_provider = get_provider,
         .get_errors = get_errors,
         .image = output_readback,
         .reference = reference_readback,
         .frame_index = frame_index};
      TestDynamicResolution(app, LARGE, strcmp(argv[1], "nvidia") == 0, [&](Size size, bool presents, bool reads, bool resets) {
         dynamic_size = size;
         draw_frame(whole, presents, reads, resets, false);
      });
      printf("ready, %d failures\n", failures);
      DestroyDevice(swapchain.handle);
      EndApp();
   }
   if (tests_helper)
   {
      if (strcmp(helper, "killed") != 0)
      {
         SwapHelper();
         draw_frame(upscaled, true, false, false, false); // Luma starts it at the present
      }
      set_step(int(Step::Upscale), 0);
      frame_index = 0;
      draw_frame(upscaled, true, false, false, false); // The settings are there after it
      if (IsDestroyMode(helper))
      {
         TestDestroyed(helper, get_provider, [&](bool presents) { draw_frame(upscaled, presents, false, false, false); }, [&] { DestroyDevice(swapchain.handle); });
         EndApp();
      }
      if (strcmp(helper, "abandoned") == 0)
      {
         const auto choose_next = [&](const char* name) {
            choose(name, 0);
            set_step(int(Step::Upscale), 0);
         };
         TestAbandoned(choose_next, get_provider, get_status, [&] { draw_frame(upscaled, true, false, false, false); });
      }
      else
         TestHelper(helper, output_readback, reference_readback, upscaled.output, get_provider, get_status, [&](bool reads) { draw_frame(upscaled, true, reads, false, false); });
   }
   // Luma takes the step's settings at the present after its first draw, and the helper may have to prepare the provider for them
   ULONGLONG longest_preparing = 0;
   std::string longest_name;
   const auto start_step = [&](const Targets& targets, int step, int part) {
      set_step(step, part);
      if (!HAS_HELPER)
         return;
      const ULONGLONG start = GetTickCount64();
      frame_index = 0;
      // And a few more with it: its textures are made at its first draw
      for (int left = 4; left > 0 && GetTickCount64() - start < 120000; left--)
      {
         if (is_preparing())
            left = 4;
         const ULONGLONG before = GetTickCount64();
         slowest = {};
         draw_frame(targets, true, false, false, Step(step) == Step::Query);
         if (const ULONGLONG time = GetTickCount64() - before; time > longest_preparing)
         {
            longest_preparing = time;
            longest_name = std::string(NAMES[step]) + ", " + std::to_string(slowest.time) + " ms of it for " + slowest.name;
         }
      }
      frame_index = 0;
      set_step(step, part); // Only the frames after it count
   };
   if (provider == "FSR 4" && !HAS_HELPER && !HasVariable("LUMA_TEST_FSR4_MODEL"))
   {
      // The library calls all its models the same
      std::vector<float> images[3];
      for (int model = 0; model < 3; model++)
      {
         choose("FSR 4", 2 + model);
         set_step(int(Step::Upscale), 0);
         draw_frame(upscaled, true, false, false, false);
         frame_index = 0;
         for (int i = 0; i < 8; i++)
            draw_frame(upscaled, false, i == 7, false, false);
         images[model] = Compress(output_readback, upscaled.output);
      }
      for (const auto& [first, second] : {std::pair(0, 1), std::pair(0, 2), std::pair(1, 2)})
      {
         const double difference = GetDifference(images[first], images[second]);
         Report(difference > 0.0001, std::format("the models {} and {} of FSR 4 give their own images", 2 + first, 2 + second), std::to_string(difference * 100.) + "%");
      }
      choose("FSR 4", 0);
   }
   std::vector<float> exposed, masked, early_exposed, early;
   for (int i = tests_helper ? int(Step::Count) : 0; i < int(Step::Count); i++)
   {
      const Step step = Step(i);
      const std::string name = NAMES[i];
      const Targets& targets = get_targets(step);
      // It's asked again once the swapchain has another size, not for a smaller output in the same one
      const std::string expected = fsr_refuses && (step == Step::Off || (!fsr_never_draws && targets.whole.width != LARGE.width)) ? "FSR 3" : provider;
      if (targets.whole != swapchain_size)
      {
         swapchain_size = targets.whole;
         swapchain.Create(swapchain_size.width, swapchain_size.height);
      }
      brightness = step == Step::PreExposure ? 4.f : (step == Step::Srgb ? SRGB_BRIGHTNESS : 1.f);
      frame_index = 0;
      // Luma takes its settings when it presents. A cut must be right at its first frames, and what isn't upscaled needs no history.
      const bool refuses = step == Step::Refusals || step == Step::Query || (step == Step::Format && !HAS_HELPER && provider.starts_with("FSR"));
      // The next provider takes the mask that FSR can't. The module knows which one.
      const bool moves_on = step == Step::Format && refuses;
      const bool own = !upscales || step == Step::Off || step == Step::None || (refuses && !moves_on);
      const int present_every = refuses || fsr_refuses || step == Step::Release ? 1 : PRESENT_EVERY;
      const int count = step == Step::Switch ? 2 * STEP_FRAMES : (step == Step::Release ? RELEASE_FRAMES + STEP_FRAMES : (step == Step::Cut ? 1 : (own ? 4 : STEP_FRAMES)));
      int part = 0;
      if (step == Step::Release)
      {
         for (const int presents : {RELEASE_FRAMES + 8, 8})
         {
            start_step(targets, i, part++);
            for (int j = 0; j < presents; j++)
               draw_frame(targets, true, false, false, false);
         }
         frame_index = 0;
      }
      if (step == Step::Cut)
      {
         // What the cut comes from must leave nothing
         std::vector<float> images[2];
         for (size_t from = 0; from < std::size(images); from++)
         {
            start_step(targets, i, 0);
            cut = from == 0 ? 0.f : 0.7f;
            for (frame_index = 1; frame_index < 12;)
               draw_frame(targets, frame_index == 1 || fsr_refuses, false, false, false);
            cut = 0.37f;
            frame_index = 0;
            draw_frame(targets, false, true, true, false);
            images[from] = Compress(output_readback, targets.output);
         }
         const double difference = GetDifference(images[0], images[1]);
         Report(difference < 0.001, name + ", the image doesn't depend on what was before", std::to_string(difference * 100.) + "%");
         frame_index = 0;
      }
      // FSR's refusals have a time of their own
      if (step == Step::Dropped && !fsr_refuses)
      {
         // Another render resolution first: the provider starts anew for the step's. What sets up its images there must not count before the GPU did it.
         std::vector<float> images[2];
         for (size_t dropped = 0; dropped < std::size(images); dropped++)
         {
            if (HAS_HELPER) // Which prepares it, however long that takes
               start_step(targets, i, 0);
            else
            {
               set_step(i, 0);
               for (frame_index = 4; frame_index < 8;)
                  draw_frame(dynamic, frame_index == 4, false, false, false);
            }
            frame_index = 0;
            drops = dropped != 0;
            if (drops)
               draw_frame(targets, false, false, false, false);
            drops = false;
            for (frame_index = 0; frame_index < 8;)
               draw_frame(targets, false, frame_index == 7, false, false);
            images[dropped] = Compress(output_readback, targets.output);
         }
         const double difference = GetDifference(images[0], images[1]);
         Report(difference < 0.001, name + ", the image is the same without it", std::to_string(difference * 100.) + "%");
         frame_index = 0;
      }
      if (step != Step::Release && step != Step::Cut && step != Step::Switch)
         start_step(targets, i, part);
      ULONGLONG longest = 0;
      std::string longest_part;
      for (int j = 0; j < count; j++)
      {
         if (step == Step::Switch && j == STEP_FRAMES)
            start_step(targets, i, part + (j - 1) / 4);
         const ULONGLONG before = GetTickCount64();
         slowest = {};
         if (j == 0 || (step == Step::Switch && j < STEP_FRAMES && j % 4 == 0))
         {
            set_step(i, part + j / 4);
            draw_frame(targets, true, false, false, step == Step::Query);
         }
         const bool is_early = HAS_HELPER && provider == "FSR 4" && j == EARLY_FRAMES - 1;
         draw_frame(targets, j % present_every == present_every - 1, is_early || j == count - 1, false, step == Step::Query);
         if (is_early)
            early = GetLeftHalf(Compress(output_readback, targets.output), targets.output);
         if (const ULONGLONG time = GetTickCount64() - before; time > longest)
         {
            longest = time;
            longest_part = "frame " + std::to_string(j) + ", " + std::to_string(slowest.time) + " ms of it for " + slowest.name;
         }
      }
      if (step == Step::Switch)
      {
         printf("       %s, the longest frame %llu ms (%s)\n", name.c_str(), longest, longest_part.c_str()); // The providers make their pipelines
         Report(!HAS_HELPER || double(longest) < MAX_FRAME, name + ", no frame waits for the helper", std::to_string(longest) + " ms");
      }
      if (step == Step::Exposure)
      {
         exposed = Compress(output_readback, targets.output);
         early_exposed = early;
      }
      if (step == Step::OtherExposure)
      {
         const double difference = GetDifference(exposed, Compress(output_readback, targets.output));
         // Luma TAA has none
         const bool reads_exposure = !own && provider != "Luma TAA";
         Report(reads_exposure ? difference > 0.001 : difference == 0., name + (reads_exposure ? ", the image depends on it" : ", the image doesn't depend on it"),
            std::to_string(difference * 100.) + "%");
      }
      // Against the same frames without what the step adds. DLSS gives other images only for its own inputs, up to its rounding.
      // Luma TAA's Low doesn't read the reactive mask.
      if (step >= Step::Reactive && step <= Step::PreExposure && !own)
      {
         const bool is_early = HAS_HELPER && provider == "FSR 4" && (step == Step::Reactive || step == Step::Transparency);
         const double difference = is_early ? GetDifference(early_exposed, early) : GetDifference(exposed, Compress(output_readback, targets.output, brightness));
         const bool depends = step == Step::Reactive ? provider != "DLSS" && provider != "FSR 4" && !(provider == "Luma TAA" && IsLowQuality()) : (step == Step::Transparency ? provider == "FSR 3" : (step == Step::Sharpened && provider.starts_with("FSR")));
         const double limit = step == Step::PreExposure ? 0.01 : (is_early ? 1e-7 : 0.001);
         Report(depends ? difference > limit : difference < limit, name + (depends ? ", the image depends on it" : ", the image doesn't depend on it"), std::to_string(difference * 100.) + "%");
      }
      if (step == Step::Transparency)
         masked = Compress(output_readback, targets.output);
      // The same frames in other images. The helper's FSR 4 doesn't always give the same (EARLY_FRAMES).
      if (!own && (step == Step::PlainDepth || step == Step::Nested) && !(HAS_HELPER && provider == "FSR 4"))
      {
         const double difference = GetDifference(step == Step::Nested ? masked : exposed, Compress(output_readback, targets.output));
         Report(difference < 0.001, name + ", the image is the usual one", std::to_string(difference * 100.) + "%");
      }
      if (step == Step::Nested)
      {
         static const Buffer guards = CreateBuffer(VkDeviceSize(LARGE.width) * LARGE.height * 8 * 9, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true); // Two mips 4 times as large and one as large
         for (const auto& [image, what, size, texel] : {std::tuple(targets.color, "color", targets.render, 8), std::tuple(targets.motion, "motion vectors", targets.render, 4),
                 std::tuple(targets.depth, "depth", targets.render, 4), std::tuple(targets.resolved, "output", targets.output, 8)})
         {
            const bool is_depth = image.image == targets.depth.image;
            VkDeviceSize bytes = 0;
            run_once([&](VkCommandBuffer commands) { bytes = ReadGuards(commands, image, size, VkDeviceSize(texel), is_depth, guards); });
            const size_t changed = CountChangedGuards(guards, bytes, is_depth);
            Report(changed == 0, std::format("{}, the other mips and layers of the {}", name, what), std::format("{} values changed", changed));
         }
      }
      if (step == Step::Region)
      {
         const size_t outside = CountOutside(output_readback, targets.output, targets.whole);
         Report(outside == 0, name + ", the rest of the target", std::to_string(outside) + " texels were written");
      }
      // RCAS limits itself by the four neighbours only: a texel darker than all of them can get slightly below 0, more so in FSR's D3D11 library
      const float min_value = step == Step::Sharpened && provider.starts_with("FSR") ? (HAS_HELPER ? -0.05f : -0.01f) : 0.f;
      if (step == Step::Srgb)
         Decode(output_readback, targets.whole);
      const Comparison result = Compare(output_readback, reference_readback, targets.output, targets.whole.width, brightness, min_value, step == Step::Srgb);
      char text[128];
      snprintf(text, sizeof(text), "error %.2f%%, highlights %.3f", result.error * 100., result.highlights);
      Report(result.invalid == 0, name + ", every value is a color", std::to_string(result.invalid) + " aren't" + result.first_invalid);
      Report(result.marker == 0.f, name + ", what the game draws after it", std::to_string(result.marker));
      const std::string used = get_provider();
      if (!own && (step != Step::Release || provider != "FSR 4")) // Which leaves anything in it when the game ignores it
         Report(result.min_alpha == 1.f && result.max_alpha == 1.f, name + ", its alpha", std::format("{} to {}", result.min_alpha, result.max_alpha));
      if (moves_on)
         Report(used != provider && used != "None", name + ", the provider that takes over", used);
      const bool is_worse = step == Step::Reactive || step == Step::Transparency || step == Step::Sharpened || step == Step::AutoExposure || step == Step::NoExposure || step == Step::Nested;
      if (!own && (is_worse || (step == Step::OtherExposure && provider != "DLSS")))
         printf("       %s, %s\n", name.c_str(), text); // How much worse than without it depends on the provider
      else if (own)
      {
         const bool is_known = (&targets == &upscaled || &targets == &stored) && step != Step::Switch && step != Step::Release;
         Report(is_known ? std::abs(result.error - OWN_ERROR) < OWN_ERROR_RANGE : result.error > MIN_OWN_ERROR, name + ", the game's own image", text);
      }
      else if (step == Step::OtherExposure)
         Report(result.error > MIN_OWN_ERROR, name + ", the worse image of a wrong one", text);
      else
         Report(result.error < GetMaxError(moves_on ? used : expected, step) + (step == Step::Srgb ? SRGB_ERROR : 0.) && result.highlights > 0.92 && result.highlights < 1.08, name + ", the upscaled image", text);
      const std::string errors = get_errors(expected.c_str());
      Report(errors.empty(), name + ", the module's checks", errors);
   }
   if (HAS_HELPER && !tests_helper)
   {
      printf("       the longest frame while the helper prepares a provider: %llu ms (%s)\n", longest_preparing, longest_name.c_str());
      Report(double(longest_preparing) < MAX_FRAME, "no frame waits for a provider's preparation", std::to_string(longest_preparing) + " ms");
   }
   printf("ready, %d failures\n", failures);
   fflush(stdout);
   while (!quit)
      draw_frame(upscaled, true, false, false, false);
   DestroyDevice(swapchain.handle);
   EndApp();
}
