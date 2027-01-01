// A small Vulkan "game" for Luma's draw events, passes, managed textures and samplers. Each step (Steps.hpp) is a frame in which the test's
// module (Main.cpp) does something to the game's calls: every texel of the game's images is compared with what the frame must have then.
// Whatever a step doesn't change stays as without Luma, so the draws after a pass prove that all the state came back.
// Usage: VulkanDrawTest.exe nvidia|amd <mode> <the module's vulkan-1.dll or -> [validate]. Presents the last step until its stdin closes.
// The modes: classic (Vulkan 1.0, one queue), modern (dynamic rendering and push descriptors, a second queue without graphics), upgraded (as
// classic with that queue, and targets of 8 bits that Luma upgrades to 16) and upgradedmodern. Each makes another device, so AMD's driver
// needs each in a folder of its own: its cache mixes up the devices of one exe.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <latch>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <Windows.h>

#include <DirectXPackedVector.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "Steps.hpp"

namespace {
using DirectX::PackedVector::XMConvertHalfToFloat;

constexpr uint32_t TARGET_SIZE = 64, SOURCE_SIZE = 256, SOURCE_MIPS = 9;
constexpr VkFormat FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT_S8_UINT;
constexpr VkImageAspectFlags DEPTH_ASPECTS = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
constexpr uint32_t STENCIL = 3;

using Color = std::array<float, 4>;
constexpr Color CONSTANTS[] = {{0.25f, 0.5f, 0.125f, 1.f}, {0.125f, 0.25f, 0.5f, 1.f}}; // 256 bytes apart
constexpr Color OTHER_CONSTANTS = {1.f, 0.5f, 0.25f, 2.f}; // The module's in Step::Original
constexpr Color BLEND = {0.5f, 0.25f, 0.5f, 1.f};
constexpr float CLEAR = 0.0625f;

struct Push
{
   float offset[2];
   float scale[2];
   Color tint;
};

constexpr Color SCENE_TINT = {1.f, 0.5f, 0.25f, 0.f};
constexpr Color OTHER_TINT = {0.5f, 0.25f, 1.f, 0.5f};

// clang-format off
#define VK_MODERN_FUNCTIONS(X) \
   X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdPushDescriptorSetKHR) X(vkCmdPushDescriptorSetWithTemplateKHR) \
   X(vkCreateDescriptorUpdateTemplate) X(vkDestroyDescriptorUpdateTemplate) X(vkCmdSetCullMode) X(vkCmdSetDepthCompareOp) X(vkSignalSemaphore)
// clang-format on
VK_MODERN_FUNCTIONS(DECLARE)
PFN_vkCmdSetSampleLocationsEXT vkCmdSetSampleLocationsEXT = nullptr; // Null without the extension, or when one sample can't be moved

bool modern = false;

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
};

Image CreateImage(uint32_t size, uint32_t mips, VkFormat format, VkImageUsageFlags usage)
{
   VkImageCreateInfo info = GetImageInfo(size, size, format, usage);
   info.mipLevels = mips;
   const VkImage image = CreateBoundImage(info);
   return {.image = image, .view = CreateView(image, format, format == DEPTH_FORMAT ? DEPTH_ASPECTS : VK_IMAGE_ASPECT_COLOR_BIT), .format = format};
}

// Every image is a color attachment in its pass and read by shaders and copies after it. `subpasses` of one color target each: with more than the
// images they take turns, and each keeps the other's. The depth isn't kept: a pass that is left in its middle must still find it when it's resumed.
VkRenderPass CreateRenderPass(const std::vector<Image>& images, uint32_t subpasses, bool depth)
{
   const uint32_t colors = uint32_t(images.size());
   const bool keeps = subpasses > colors;
   std::vector<VkAttachmentDescription> attachments(colors,
      {.samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL});
   for (uint32_t i = 0; i < colors; i++)
      attachments[i].format = images[i].format;
   if (depth)
      attachments.push_back({.format = DEPTH_FORMAT,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL});
   const VkAttachmentReference references[] = {{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, {1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}};
   constexpr uint32_t OTHERS[] = {1, 0};
   const VkAttachmentReference depth_reference = {colors, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
   std::vector<VkSubpassDescription> descriptions;
   std::vector<VkSubpassDependency> dependencies;
   constexpr VkPipelineStageFlags OUTPUT = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   constexpr VkAccessFlags WRITE = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   constexpr VkAccessFlags READ = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
   for (uint32_t i = 0; i < subpasses; i++)
   {
      descriptions.push_back({.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .colorAttachmentCount = keeps ? 1 : colors / subpasses,
         .pColorAttachments = &references[i % 2],
         .pDepthStencilAttachment = depth ? &depth_reference : nullptr,
         .preserveAttachmentCount = keeps && i > 0 ? 1u : 0u,
         .pPreserveAttachments = &OTHERS[i % 2]});
      for (uint32_t before = 0; keeps && before < i; before++)
         dependencies.push_back({before, i, OUTPUT, OUTPUT, WRITE, READ | WRITE, 0});
      dependencies.push_back({VK_SUBPASS_EXTERNAL, i, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, OUTPUT, VK_ACCESS_MEMORY_WRITE_BIT, READ | WRITE, 0});
      dependencies.push_back({i, VK_SUBPASS_EXTERNAL, OUTPUT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, WRITE, VK_ACCESS_MEMORY_READ_BIT, 0});
   }
   const VkRenderPassCreateInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = uint32_t(attachments.size()),
      .pAttachments = attachments.data(),
      .subpassCount = subpasses,
      .pSubpasses = descriptions.data(),
      .dependencyCount = uint32_t(dependencies.size()),
      .pDependencies = dependencies.data()};
   return CREATE(RenderPass, info);
}

struct Pass
{
   VkRenderPass pass = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   std::vector<Image> colors;
   Image depth;
   bool dynamic = false; // Dynamic rendering in the modern mode
   float clear = 0.f;
};

Pass CreatePass(std::vector<Image> colors, Image depth, uint32_t subpasses, bool dynamic, float clear)
{
   Pass pass = {.colors = std::move(colors), .depth = depth, .dynamic = dynamic && modern, .clear = clear};
   pass.pass = CreateRenderPass(pass.colors, subpasses, depth.image != VK_NULL_HANDLE);
   std::vector<VkImageView> views;
   for (const Image& color : pass.colors)
      views.push_back(color.view);
   if (depth.image)
      views.push_back(depth.view);
   pass.framebuffer = CreateFramebuffer(pass.pass, TARGET_SIZE, TARGET_SIZE, views);
   return pass;
}

// Leaves it in the copies' layout
void ReadBack(VkCommandBuffer commands, const Image& image, VkImageLayout layout, const Buffer& buffer, VkDeviceSize offset)
{
   Transition(commands, image.image, layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
   CopyToBuffer(commands, image.image, TARGET_SIZE, TARGET_SIZE, buffer, offset);
}

void BeginPass(VkCommandBuffer commands, const Pass& pass, VkSubpassContents contents = VK_SUBPASS_CONTENTS_INLINE)
{
   std::vector<VkClearValue> clears(pass.colors.size(), {.color = {{pass.clear, pass.clear, pass.clear, pass.clear}}});
   clears.push_back({.depthStencil = {1.f, 0}});
   if (!pass.dynamic)
   {
      const VkRenderPassBeginInfo info = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = pass.pass,
         .framebuffer = pass.framebuffer,
         .renderArea = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}},
         .clearValueCount = uint32_t(clears.size()),
         .pClearValues = clears.data()};
      vkCmdBeginRenderPass(commands, &info, contents);
      return;
   }
   std::vector<VkRenderingAttachmentInfo> colors;
   for (const Image& color : pass.colors)
   {
      Transition(commands, color.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      colors.push_back({.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
         .imageView = color.view,
         .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .clearValue = clears[0]});
   }
   const VkRenderingAttachmentInfo depth = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = pass.depth.view,
      .imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .clearValue = clears.back()};
   if (pass.depth.image)
      Transition(commands, pass.depth.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, DEPTH_ASPECTS);
   const VkRenderingInfo info = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}},
      .layerCount = 1,
      .colorAttachmentCount = uint32_t(colors.size()),
      .pColorAttachments = colors.data(),
      .pDepthAttachment = pass.depth.image ? &depth : nullptr,
      .pStencilAttachment = pass.depth.image ? &depth : nullptr};
   vkCmdBeginRendering(commands, &info);
}

void EndPass(VkCommandBuffer commands, const Pass& pass)
{
   if (!pass.dynamic)
   {
      vkCmdEndRenderPass(commands);
      return;
   }
   vkCmdEndRendering(commands);
   for (const Image& color : pass.colors)
      Transition(commands, color.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

enum class Depth
{
   None,
   Mark, // Writes the depth and STENCIL
   Marked, // Only where both were written
};

// `has_module`: else the pixel shader's code is in its stage (VK_KHR_maintenance5)
VkPipeline CreatePipeline(VkPipelineLayout layout, const Pass& pass, uint32_t subpass, const char* pixel, Depth depth, bool blend_constants, bool has_module = true)
{
   static const VkShaderModule vertex = LoadShader("QuadVS");
   GraphicsPipelineState state(layout, pass.dynamic ? VK_NULL_HANDLE : pass.pass, GetStage(VK_SHADER_STAGE_VERTEX_BIT, vertex, "QuadVS"),
      GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, has_module ? LoadShader(pixel) : VK_NULL_HANDLE, pixel));
   const std::vector<char> code = has_module ? std::vector<char>() : ReadShader(pixel);
   const VkShaderModuleCreateInfo inline_code = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size(), .pCode = reinterpret_cast<const uint32_t*>(code.data())};
   if (!has_module)
      state.stages[1].pNext = &inline_code;
   state.info.subpass = subpass;
   const VkVertexInputBindingDescription binding = {0, sizeof(float) * 2, VK_VERTEX_INPUT_RATE_VERTEX};
   const VkVertexInputAttributeDescription attribute = {0, 0, VK_FORMAT_R32G32_SFLOAT, 0};
   state.vertex_input.vertexBindingDescriptionCount = state.vertex_input.vertexAttributeDescriptionCount = 1;
   state.vertex_input.pVertexBindingDescriptions = &binding;
   state.vertex_input.pVertexAttributeDescriptions = &attribute;
   if (modern)
      state.rasterization.cullMode = VK_CULL_MODE_FRONT_AND_BACK; // It's dynamic then
   // Off with a depth image: it would have to be made for it
   const VkPipelineSampleLocationsStateCreateInfoEXT locations = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT,
      .sampleLocationsEnable = !pass.depth.image,
      .sampleLocationsInfo = {.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT, .sampleLocationsPerPixel = VK_SAMPLE_COUNT_1_BIT}};
   if (vkCmdSetSampleLocationsEXT)
      state.multisample.pNext = &locations;
   const VkStencilOpState stencil = {.passOp = depth == Depth::Mark ? VK_STENCIL_OP_REPLACE : VK_STENCIL_OP_KEEP,
      .compareOp = depth == Depth::Marked ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_ALWAYS,
      .compareMask = 0xFF,
      .writeMask = 0xFF};
   state.depth_stencil = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = depth != Depth::None,
      .depthWriteEnable = depth == Depth::Mark,
      .depthCompareOp = depth == Depth::Marked ? VK_COMPARE_OP_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL,
      .stencilTestEnable = depth != Depth::None,
      .front = stencil,
      .back = stencil};
   state.targets[0] = state.targets[1] = {.blendEnable = VK_TRUE,
      .srcColorBlendFactor = blend_constants ? VK_BLEND_FACTOR_CONSTANT_COLOR : VK_BLEND_FACTOR_ONE,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .srcAlphaBlendFactor = blend_constants ? VK_BLEND_FACTOR_CONSTANT_ALPHA : VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .colorWriteMask = 0xF};
   const uint32_t colors = subpass == 0 && pass.colors.size() == 2 && strcmp(pixel, "ReplacedPS") == 0 ? 2 : 1;
   state.blend.attachmentCount = colors;
   // All in every pipeline: a static one would forget what was set. Nothing sets the depth bias, which is off.
   const VkDynamicState states[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
      VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT};
   state.dynamic.dynamicStateCount = vkCmdSetSampleLocationsEXT ? 8u : modern ? 7u
                                                                              : 5u;
   state.dynamic.pDynamicStates = states;
   const VkFormat formats[] = {pass.colors.front().format, pass.colors.back().format};
   const VkFormat depth_format = pass.depth.image ? DEPTH_FORMAT : VK_FORMAT_UNDEFINED;
   const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = colors,
      .pColorAttachmentFormats = formats,
      .depthAttachmentFormat = depth_format,
      .stencilAttachmentFormat = depth_format};
   if (pass.dynamic)
      state.info.pNext = &rendering;
   return state.Create();
}

constexpr VkShaderStageFlags STAGES = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

VkPipelineLayout CreateLayout(VkDescriptorSetLayout first, VkDescriptorSetLayout second)
{
   const VkDescriptorSetLayout sets[] = {first, second};
   return CreatePipelineLayout(sets, {STAGES, 0, sizeof(Push)});
}

// What the frame's images must be, by step
struct Expected
{
   Step step;
   bool luma = false; // The module is loaded and on
   bool passes = false; // The managed textures have what the last passes wrote, by `after`
   bool after = false;
   uint32_t sized = 0; // The width of the one made with the swapchain's
   float bias = 0.f;
   bool immutable = false;

   // The target when the hooked draw comes, without it and what follows
   static Color GetBefore(uint32_t x, uint32_t y)
   {
      Color color = {CLEAR, CLEAR, CLEAR, CLEAR};
      for (size_t i = 0; i < 4 && x < 32 && y < 48 && x < 40; i++)
         color[i] += CONSTANTS[1][i] * SCENE_TINT[i] * BLEND[i];
      return color;
   }

   // The hooked draw covers 33x32 pixels from 16, cut by the scissor at 40. The next one is its second triangle, over the first diagonal.
   static bool IsHooked(uint32_t x, uint32_t y) { return x >= 16 && x < 40 && y >= 16 && y < 48; }

   static float GetHooked(size_t channel) { return CONSTANTS[1][channel] + SCENE_TINT[channel]; }

   Color GetScene(uint32_t x, uint32_t y) const
   {
      Color color = GetBefore(x, y);
      if (step == Step::Replace && x < 16 && y < 16)
         color = {0.5f, 0.25f, 0.125f, 1.f};
      const bool second = (float(x) - 15.5f) / 33.f + (float(y) - 15.5f) / 32.f > 1.f;
      const int draws = (step == Step::Skip || step == Step::Replace ? 0 : step == Step::Twice ? 2
                                                                                               : 1) +
         second;
      for (size_t i = 0; i < 4; i++)
      {
         if (IsHooked(x, y))
            color[i] += float(draws) * GetHooked(i);
         // Its first draw has the module's constants, and 0.5 in the scene's image
         if (IsHooked(x, y) && step == Step::Original)
            color[i] += OTHER_CONSTANTS[i] - CONSTANTS[1][i] + SCENE_TINT[i] * 0.5f;
         if (x < 32 && y < 48)
            color[i] += CONSTANTS[1][i] * SCENE_TINT[i] * 0.5f * BLEND[i];
      }
      return color;
   }

   Color GetFilled(uint32_t x, uint32_t y) const
   {
      const Color scene = GetScene(x, y);
      const bool first = x < 32;
      Color color = {};
      if (first && step == Step::Skip)
         return color;
      // Luma's dispatch reads what the pass before it wrote in the managed texture: 0.75, 0.5, 0.375, 1.25
      if (first && step == Step::Dispatch)
         return {1.25f, 0.75f, 0.5f, 2.25f};
      for (size_t i = 0; i < 4; i++)
         color[i] = (CONSTANTS[0][i] + OTHER_TINT[i] * scene[i]) * (first && step == Step::Twice ? 2.f : 1.f);
      return color;
   }

   Color GetReplaced(uint32_t x, uint32_t y) const
   {
      if (!luma)
         return {0.25f, 0.5f, 0.75f, 1.f};
      const float target = GetBefore(x, y)[1] + (after && IsHooked(x, y) ? GetHooked(1) : 0.f);
      return {passes ? 0.75f : 0.f, passes ? 0.25f + 0.5f + target : 0.f, 0.375f, sized ? float(sized) + 1.f : 1.f};
   }

   Color GetReplacedSecond(uint32_t x, uint32_t y) const
   {
      if (!luma)
         return {1.f, 0.75f, 0.5f, 0.25f};
      if (step != Step::Tags)
         return {};
      const Color before = GetBefore(x, y);
      return {before[0], before[1], before[2], GetScene(x, y)[0]};
   }

   // Rows of 16: a set written once, an immutable sampler, push descriptors and a template of them
   Color GetSampled(uint32_t y) const
   {
      const uint32_t row = y / 16;
      if ((row == 1 && !immutable) || (row >= 2 && !modern))
         return {};
      const float mip = 2.f + (row == 1 ? (luma || step == Step::Off ? -1.f : 0.f) : bias);
      return {mip, mip, mip, mip};
   }
};
} // namespace

int main(int argc, char** argv)
{
   if (argc < 4)
      Fail("usage: nvidia|amd classic|modern|upgraded|upgradedmodern <the module's vulkan-1.dll or -> [validate]", argc);
   const std::string mode = argv[2];
   if (mode != "classic" && mode != "modern" && mode != "upgraded" && mode != "upgradedmodern")
      Fail("no such mode", 0);
   modern = mode.ends_with("modern");
   const bool upgraded = mode.starts_with("upgraded"), has_async_queue = mode != "classic";
   if (upgraded)
      SetEnvironmentVariableA("LUMA_TEST_UPGRADES", "1"); // The module's rules
   const bool validate = argc > 4 && strcmp(argv[4], "validate") == 0;
   const HMODULE luma = strcmp(argv[3], "-") != 0 ? LoadLibraryA(argv[3]) : nullptr;
   if (!luma && strcmp(argv[3], "-") != 0)
      Fail("the module's vulkan-1.dll", GetLastError());
   if (!luma && upgraded)
      Fail("nothing upgrades the targets without the module", 0);
   const auto is_ready = reinterpret_cast<bool (*)()>(luma ? GetProcAddress(luma, "LumaTestReady") : nullptr);
   const auto set_step = reinterpret_cast<void (*)(int)>(luma ? GetProcAddress(luma, "LumaTestStep") : nullptr);
   const auto get_alive = reinterpret_cast<int (*)()>(luma ? GetProcAddress(luma, "LumaTestAlive") : nullptr);
   const auto get_errors = reinterpret_cast<const char* (*)()>(luma ? GetProcAddress(luma, "LumaTestErrors") : nullptr);
   const auto is_patched = reinterpret_cast<bool (*)()>(luma ? GetProcAddress(luma, "LumaTestPatched") : nullptr);
   const auto run_readbacks = reinterpret_cast<bool (*)(bool)>(luma ? GetProcAddress(luma, "LumaTestReadbacks") : nullptr);
   const auto test_trace = reinterpret_cast<const char* (*)(VkDevice)>(luma ? GetProcAddress(luma, "LumaTestTrace") : nullptr);
   if (luma && (!is_ready || !is_patched || !set_step || !get_errors || !get_alive || !run_readbacks || !test_trace))
      Fail("the module isn't this test's", 0);

   CreateInstance("Luma draw test", modern ? VK_API_VERSION_1_3 : VK_API_VERSION_1_0, validate ? &OnMessage : nullptr);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily(), compute_family = FindComputeFamily();
   if (has_async_queue && compute_family == UINT32_MAX)
      Fail("the gpu has no queue without graphics", 0);

   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan draw test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);

   const VkDeviceQueueCreateInfo queue_infos[] = {GetQueueInfo(family), GetQueueInfo(compute_family)};
   std::vector<const char*> device_extensions = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
   if (modern)
      device_extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
   bool sample_locations = false;
   if (modern)
   {
      VkPhysicalDeviceSampleLocationsPropertiesEXT locations = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLE_LOCATIONS_PROPERTIES_EXT};
      VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &locations};
      if (HasExtension(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME))
      {
         reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceProperties2"))(physical_device, &properties);
         sample_locations = (locations.sampleLocationSampleCounts & VK_SAMPLE_COUNT_1_BIT) != 0;
      }
      if (sample_locations)
         device_extensions.push_back(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME);
      printf("  the sample locations are %s\n", sample_locations ? "dynamic" : "the standard ones, the gpu can't move a single sample");
   }
   const bool has_inline_code = modern && upgraded && HasExtension(VK_KHR_MAINTENANCE_5_EXTENSION_NAME); // For RULE_SHADER
   if (has_inline_code)
      device_extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
   else if (modern && upgraded)
      printf("  no shader's code is in a pipeline's info, the gpu has no VK_KHR_maintenance5\n");
   VkPhysicalDeviceMaintenance5FeaturesKHR maintenance5 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR, .maintenance5 = VK_TRUE};
   VkPhysicalDeviceVulkan12Features features12 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = has_inline_code ? &maintenance5 : nullptr, .timelineSemaphore = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &features12, .dynamicRendering = VK_TRUE};
   const VkPhysicalDeviceFeatures features = {.samplerAnisotropy = VK_TRUE};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = modern ? &features13 : nullptr,
      .queueCreateInfoCount = has_async_queue ? 2u : 1u,
      .pQueueCreateInfos = queue_infos,
      .enabledExtensionCount = uint32_t(device_extensions.size()),
      .ppEnabledExtensionNames = device_extensions.data(),
      .pEnabledFeatures = &features});
   if (modern)
   {
      VK_MODERN_FUNCTIONS(LOAD_DEVICE)
      if (sample_locations)
      {
         LOAD_DEVICE(vkCmdSetSampleLocationsEXT)
      }
   }
   const VkQueue queue = GetQueue(family), async_queue = has_async_queue ? GetQueue(compute_family) : VK_NULL_HANDLE;
   swapchain.Create(160, 90);

   constexpr VkImageUsageFlags TARGET = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
   constexpr const char* NAMES[] = {"the scene", "the dispatches' image", "the replaced shader's first target", "its second target", "the first subpass's target",
      "the second subpass's target", "the secondary command buffer's target", "the sampled mips", "the first target of a pass that keeps them", "its second target"};
   const VkFormat target_format = upgraded ? VK_FORMAT_R8G8B8A8_UNORM : FORMAT;
   std::array<Image, 10> images;
   for (size_t i = 0; i < images.size(); i++)
      images[i] = CreateImage(TARGET_SIZE, 1, i == 1 || i == 7 ? FORMAT : target_format, i == 1 ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT : TARGET);
   const auto& [scene_image, filled, replaced, replaced_second, subpass_first, subpass_second, secondary_target, sampled, kept_first, kept_second] = images;
   const Image depth = CreateImage(TARGET_SIZE, 1, DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   const Image source = CreateImage(SOURCE_SIZE, SOURCE_MIPS, FORMAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
   const Pass scene_pass = CreatePass({scene_image}, depth, 1, true, CLEAR);
   const Pass replaced_pass = CreatePass({replaced, replaced_second}, {}, 1, true, 0.f);
   const Pass subpasses = CreatePass({subpass_first, subpass_second}, {}, 2, false, 0.25f);
   const Pass kept_pass = CreatePass({kept_first, kept_second}, {}, KEPT_SUBPASSES, false, 0.25f);
   const Pass secondary_pass = CreatePass({secondary_target}, {}, 1, false, 0.25f);
   const Pass sampled_pass = CreatePass({sampled}, {}, 1, true, 0.f);

   constexpr VkDeviceSize IMAGE_BYTES = TARGET_SIZE * TARGET_SIZE * 8;
   const Buffer readback = CreateBuffer(IMAGE_BYTES * images.size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   const Buffer constants = CreateBuffer(512, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
   memcpy(constants.data, &CONSTANTS[0], sizeof(Color));
   memcpy(constants.data + 256, &CONSTANTS[1], sizeof(Color));
   // The quad starts at 64 bytes, its indices at 128, then the arguments of the indirect calls
   const Buffer geometry = CreateBuffer(256, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
   constexpr VkDeviceSize DRAW_ARGUMENTS = 160, DISPATCH_ARGUMENTS = 192;
   constexpr VkDrawIndexedIndirectCommand SECOND_TRIANGLE = {3, 1, 3, 0, 0};
   constexpr VkDispatchIndirectCommand HALF_IMAGE = {TARGET_SIZE / 16, TARGET_SIZE / 8, 1};
   memcpy(geometry.data + DRAW_ARGUMENTS, &SECOND_TRIANGLE, sizeof(SECOND_TRIANGLE));
   memcpy(geometry.data + DISPATCH_ARGUMENTS, &HALF_IMAGE, sizeof(HALF_IMAGE));
   constexpr float VERTICES[] = {0.f, 0.f, 1.f, 0.f, 0.f, 1.f, 1.f, 1.f};
   constexpr uint16_t INDICES[] = {0, 1, 2, 2, 1, 3};
   memcpy(geometry.data + 64, VERTICES, sizeof(VERTICES));
   memcpy(geometry.data + 128, INDICES, sizeof(INDICES));

   const VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR,
      .minFilter = VK_FILTER_LINEAR,
      .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
      .anisotropyEnable = VK_TRUE,
      .maxAnisotropy = 4.f,
      .maxLod = VK_LOD_CLAMP_NONE};
   const VkSampler sampler = CREATE(Sampler, sampler_info);
   // Without an upgrade of Luma's. It's gone before the first frame, and no shader reads its descriptor.
   const VkSamplerCreateInfo point_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   VkSampler destroyed_sampler = VK_NULL_HANDLE;
   Check(vkCreateSampler(device, &point_info, nullptr, &destroyed_sampler), "vkCreateSampler");

   const VkDescriptorSetLayoutBinding constants_binding[] = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, STAGES, nullptr}, {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, STAGES, nullptr}};
   const VkDescriptorSetLayout constants_layout = CreateSetLayout(constants_binding);
   const std::vector<VkDescriptorSetLayoutBinding> image_bindings = {{1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, STAGES, nullptr}, {2, VK_DESCRIPTOR_TYPE_SAMPLER, 1, STAGES, nullptr},
      {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, STAGES, nullptr}, {4, VK_DESCRIPTOR_TYPE_SAMPLER, 1, STAGES, nullptr}};
   const VkDescriptorSetLayout images_layout = CreateSetLayout(image_bindings);
   const VkPipelineLayout layout = CreateLayout(constants_layout, images_layout);
   const VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1}, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}, {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 4}, {VK_DESCRIPTOR_TYPE_SAMPLER, 8}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4}};
   const VkDescriptorPool pool = CreateSetPool(5, sizes);
   const VkDescriptorSet constants_set = AllocateSet(pool, constants_layout), draw_set = AllocateSet(pool, images_layout), fill_set = AllocateSet(pool, images_layout);
   const VkDescriptorBufferInfo constants_info = {constants.buffer, 0, sizeof(Color)};
   const VkDescriptorImageInfo source_info = {.imageView = source.view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, sampler_descriptor = {.sampler = sampler}, combined_info = {sampler, source.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, destroyed_descriptor = {.sampler = destroyed_sampler},
                               scene_info = {.imageView = scene_image.view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                               filled_info = {.imageView = filled.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
   const auto write_image = [](VkDescriptorSet set, uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo& info) {
      return VkWriteDescriptorSet{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pImageInfo = &info};
   };
   const VkWriteDescriptorSet writes[] = {{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                             .dstSet = constants_set,
                                             .descriptorCount = 1,
                                             .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                                             .pBufferInfo = &constants_info},
      write_image(constants_set, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, combined_info),
      write_image(draw_set, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, source_info), write_image(draw_set, 2, VK_DESCRIPTOR_TYPE_SAMPLER, sampler_descriptor),
      write_image(draw_set, 4, VK_DESCRIPTOR_TYPE_SAMPLER, destroyed_descriptor),
      write_image(fill_set, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, scene_info), write_image(fill_set, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, filled_info)};
   vkUpdateDescriptorSets(device, uint32_t(std::size(writes)), writes, 0, nullptr);
   vkDestroySampler(device, destroyed_sampler, nullptr);

   const VkPipeline first_pipeline = CreatePipeline(layout, scene_pass, 0, "FirstPS", Depth::Mark, true);
   const VkPipeline hooked_pipeline = CreatePipeline(layout, scene_pass, 0, "HookedPS", Depth::None, false);
   const VkPipeline last_pipeline = CreatePipeline(layout, scene_pass, 0, "LastPS", Depth::Marked, true);
   const VkPipeline replaced_pipeline = CreatePipeline(layout, replaced_pass, 0, "ReplacedPS", Depth::None, false);
   const VkPipeline subpass_pipeline = CreatePipeline(layout, subpasses, 1, "SubpassPS", Depth::None, false);
   std::array<VkPipeline, KEPT_SUBPASSES> kept_pipelines;
   for (uint32_t i = 0; i < KEPT_SUBPASSES; i++)
      kept_pipelines[i] = CreatePipeline(layout, kept_pass, i, "KeptPS", Depth::None, false);
   const VkPipeline secondary_pipeline = CreatePipeline(layout, secondary_pass, 0, "SecondaryPS", Depth::None, false);
   const VkPipeline sample_pipeline = CreatePipeline(layout, sampled_pass, 0, "SamplePS", Depth::None, false);
   const VkPipeline fill_pipeline = CreateComputePipeline(layout, LoadShader("FillCS"), "FillCS");
   VkPipelineLayout push_layout = VK_NULL_HANDLE, immutable_layout = VK_NULL_HANDLE;
   VkPipeline push_pipeline = VK_NULL_HANDLE, immutable_pipeline = VK_NULL_HANDLE;
   VkDescriptorSet immutable_set = VK_NULL_HANDLE;
   VkDescriptorUpdateTemplate push_template = VK_NULL_HANDLE;
   const VkDescriptorImageInfo push_data[] = {source_info, sampler_descriptor};
   if (modern)
   {
      const VkDescriptorSetLayout push_set_layout = CreateSetLayout(std::span(image_bindings).first(2), VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR);
      push_layout = CreateLayout(constants_layout, push_set_layout);
      push_pipeline = CreatePipeline(push_layout, sampled_pass, 0, "SamplePS", Depth::None, false);
      const VkDescriptorUpdateTemplateEntry entries[] = {{1, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 0, 0}, {2, 0, 1, VK_DESCRIPTOR_TYPE_SAMPLER, sizeof(VkDescriptorImageInfo), 0}};
      const VkDescriptorUpdateTemplateCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO,
         .descriptorUpdateEntryCount = 2,
         .pDescriptorUpdateEntries = entries,
         .templateType = VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR,
         .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .pipelineLayout = push_layout,
         .set = 1};
      push_template = CREATE(DescriptorUpdateTemplate, info);
   }
   // In a step with an LOD bias: an immutable sampler keeps the one its layout was made with
   const auto create_immutable = [&] {
      std::vector<VkDescriptorSetLayoutBinding> bindings = image_bindings;
      bindings[1].pImmutableSamplers = &sampler;
      const VkDescriptorSetLayout set_layout = CreateSetLayout(bindings);
      immutable_layout = CreateLayout(constants_layout, set_layout);
      immutable_pipeline = CreatePipeline(immutable_layout, sampled_pass, 0, "SamplePS", Depth::None, false);
      immutable_set = AllocateSet(pool, set_layout);
      const VkWriteDescriptorSet write = write_image(immutable_set, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, source_info);
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
   };

   const VkCommandPool command_pool = CreateCommandPool(family);
   const VkCommandBuffer commands = AllocateCommands(command_pool);
   const VkCommandBuffer secondary = AllocateCommands(command_pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
   const VkSemaphore acquired = CreateSemaphoreObject();
   const VkFence fence = CreateFence();
   const VkQueryPoolCreateInfo query_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
   const VkQueryPool queries = CREATE(QueryPool, query_info);
   const VkSemaphoreTypeCreateInfo timeline_type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
   const VkSemaphore timeline = modern ? CreateSemaphoreObject(&timeline_type) : VK_NULL_HANDLE;
   uint64_t timeline_value = 0;
   std::atomic<ULONGLONG> submit_start = 0;
   std::thread([&] {
      for (;; Sleep(100))
      {
         if (const ULONGLONG start = submit_start; start != 0 && GetTickCount64() - start > 10000)
            Fail("vkQueueSubmit waits for the GPU", 0);
      }
   }).detach();
   const auto submit_and_wait = [&](VkQueue target, std::span<const VkCommandBuffer> recorded) {
      const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = uint32_t(recorded.size()), .pCommandBuffers = recorded.data()};
      Check(vkQueueSubmit(target, 1, &submit, fence), "vkQueueSubmit");
      WaitAndReset(fence);
   };

   const auto set_state = [&](VkCommandBuffer target, const VkRect2D& scissor) {
      const VkViewport viewport = {float(scissor.offset.x), float(scissor.offset.y), float(TARGET_SIZE), float(scissor.extent.height), 0.f, 1.f};
      vkCmdSetViewport(target, 0, 1, &viewport);
      vkCmdSetScissor(target, 0, 1, &scissor);
      vkCmdSetBlendConstants(target, BLEND.data());
      vkCmdSetStencilReference(target, VK_STENCIL_FACE_FRONT_AND_BACK, STENCIL);
      if (modern)
      {
         vkCmdSetCullMode(target, VK_CULL_MODE_NONE);
         vkCmdSetDepthCompareOp(target, VK_COMPARE_OP_LESS_OR_EQUAL);
         constexpr VkSampleLocationEXT CENTER = {0.5f, 0.5f};
         const VkSampleLocationsInfoEXT locations = {.sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
            .sampleLocationsPerPixel = VK_SAMPLE_COUNT_1_BIT,
            .sampleLocationGridSize = {1, 1},
            .sampleLocationsCount = 1,
            .pSampleLocations = &CENTER};
         if (vkCmdSetSampleLocationsEXT)
            vkCmdSetSampleLocationsEXT(target, &locations);
      }
      constexpr VkDeviceSize VERTEX_OFFSET = 64;
      vkCmdBindVertexBuffers(target, 0, 1, &geometry.buffer, &VERTEX_OFFSET);
      vkCmdBindIndexBuffer(target, geometry.buffer, 128, VK_INDEX_TYPE_UINT16);
   };
   const auto bind = [&](VkCommandBuffer target, VkPipelineBindPoint point, VkPipelineLayout used, VkDescriptorSet set, uint32_t offset, const Push& push) {
      const VkDescriptorSet sets[] = {constants_set, set};
      vkCmdBindDescriptorSets(target, point, used, 0, set ? 2 : 1, sets, 1, &offset);
      vkCmdPushConstants(target, used, STAGES, 0, sizeof(push), &push);
   };
   constexpr VkRect2D WHOLE = {{0, 0}, {TARGET_SIZE, TARGET_SIZE}};
   constexpr Push FULL_QUAD = {{0.f, 0.f}, {1.f, 1.f}, OTHER_TINT};

   Expected expected;
   const auto record_scene = [&](VkCommandBuffer commands, const Pass& pass) {
      // From the first draw on, a draw sets only what differs from the one before
      BeginPass(commands, pass);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, first_pipeline);
      set_state(commands, WHOLE);
      constexpr VkRect2D SCISSOR = {{0, 0}, {40, 48}};
      vkCmdSetScissor(commands, 0, 1, &SCISSOR);
      bind(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, draw_set, 256, {{0.f, 0.f}, {0.5f, 1.f}, SCENE_TINT});
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, hooked_pipeline);
      constexpr float MIDDLE[] = {0.25f, 0.25f, 0.515625f, 0.5f}, EVERYWHERE[] = {0.f, 0.f, 1.f, 1.f};
      vkCmdPushConstants(commands, layout, STAGES, 0, sizeof(MIDDLE), MIDDLE);
      if (expected.step == Step::Query)
         vkCmdBeginQuery(commands, queries, 0, 0);
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      if (expected.step == Step::Query)
         vkCmdEndQuery(commands, queries, 0);
      vkCmdDrawIndexedIndirect(commands, geometry.buffer, DRAW_ARGUMENTS, 1, 0);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, last_pipeline);
      vkCmdPushConstants(commands, layout, STAGES, 0, sizeof(EVERYWHERE), EVERYWHERE);
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      EndPass(commands, pass);
   };

   bool cleared = false;
   const auto record = [&](VkImage back_buffer) {
      const VkCommandBufferInheritanceInfo inheritance = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO, .renderPass = secondary_pass.pass, .framebuffer = secondary_pass.framebuffer};
      Begin(secondary, &inheritance);
      vkCmdBindPipeline(secondary, VK_PIPELINE_BIND_POINT_GRAPHICS, secondary_pipeline);
      set_state(secondary, WHOLE);
      bind(secondary, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, draw_set, 0, FULL_QUAD);
      vkCmdDrawIndexed(secondary, 6, 1, 0, 0, 0);
      End(secondary);

      Begin(commands);
      if (!cleared)
      {
         Transition(commands, source.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
         for (uint32_t mip = 0; mip < SOURCE_MIPS; mip++)
         {
            const VkClearColorValue value = {{float(mip), float(mip), float(mip), float(mip)}};
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, 0, 1};
            vkCmdClearColorImage(commands, source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);
         }
         Transition(commands, source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
         cleared = true;
      }

      if (expected.step == Step::Query)
         vkCmdResetQueryPool(commands, queries, 0, 1);
      record_scene(commands, scene_pass);

      constexpr VkClearColorValue ZERO = {};
      Transition(commands, filled.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdClearColorImage(commands, filled.image, VK_IMAGE_LAYOUT_GENERAL, &ZERO, 1, &COLOR_RANGE);
      Transition(commands, filled.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, fill_pipeline);
      bind(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, fill_set, 0, {{0.f, 0.f}, {0.f, 0.f}, OTHER_TINT});
      vkCmdDispatch(commands, TARGET_SIZE / 16, TARGET_SIZE / 8, 1);
      Transition(commands, filled.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
      constexpr float RIGHT[] = {32.f, 0.f};
      vkCmdPushConstants(commands, layout, STAGES, 0, sizeof(RIGHT), RIGHT);
      vkCmdDispatchIndirect(commands, geometry.buffer, DISPATCH_ARGUMENTS);

      BeginPass(commands, replaced_pass);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, replaced_pipeline);
      set_state(commands, WHOLE);
      bind(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, draw_set, 0, FULL_QUAD);
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      EndPass(commands, replaced_pass);

      BeginPass(commands, subpasses);
      vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, subpass_pipeline);
      vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      EndPass(commands, subpasses);

      BeginPass(commands, kept_pass);
      for (uint32_t i = 0; i < KEPT_SUBPASSES; i++)
      {
         if (i > 0)
            vkCmdNextSubpass(commands, VK_SUBPASS_CONTENTS_INLINE);
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, kept_pipelines[i]);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      }
      EndPass(commands, kept_pass);

      BeginPass(commands, secondary_pass, VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS);
      vkCmdExecuteCommands(commands, 1, &secondary);
      EndPass(commands, secondary_pass);

      BeginPass(commands, sampled_pass);
      for (uint32_t row = 0; row < 4; row++)
      {
         if ((row == 1 && !immutable_pipeline) || (row >= 2 && !modern))
            continue;
         const VkPipelineLayout used = row == 0 ? layout : row == 1 ? immutable_layout
                                                                    : push_layout;
         vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, row == 0 ? sample_pipeline : row == 1 ? immutable_pipeline
                                                                                                            : push_pipeline);
         // 256 texels over 64 pixels, both ways: the row is a quarter of the image
         set_state(commands, WHOLE);
         const VkRect2D scissor = {{0, int32_t(row * 16)}, {TARGET_SIZE, 16}};
         vkCmdSetScissor(commands, 0, 1, &scissor);
         bind(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, used, row == 0 ? draw_set : row == 1 ? immutable_set
                                                                                              : VK_NULL_HANDLE,
            0, FULL_QUAD);
         const VkWriteDescriptorSet pushed[] = {write_image(VK_NULL_HANDLE, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, source_info),
            write_image(VK_NULL_HANDLE, 2, VK_DESCRIPTOR_TYPE_SAMPLER, sampler_descriptor)};
         if (row == 2)
            vkCmdPushDescriptorSetKHR(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, used, 1, 2, pushed);
         else if (row == 3)
            vkCmdPushDescriptorSetWithTemplateKHR(commands, push_template, used, 1, push_data);
         vkCmdDrawIndexed(commands, 6, 1, 0, 0, 0);
      }
      EndPass(commands, sampled_pass);

      for (size_t i = 0; i < images.size(); i++)
         ReadBack(commands, images[i], i == 1 ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, readback, IMAGE_BYTES * i);
      ClearForPresent(commands, back_buffer);
      End(commands);
   };
   const auto draw_frame = [&] {
      PumpMessages();
      const uint32_t index = swapchain.Acquire(acquired);
      if (modern)
      {
         // Before the frame, whose passes make textures of Luma's. Signaled after its submit: if Luma waits for the GPU in there, it waits forever.
         timeline_value++;
         constexpr VkPipelineStageFlags WAIT = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
         const VkTimelineSemaphoreSubmitInfo values = {
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, .waitSemaphoreValueCount = 1, .pWaitSemaphoreValues = &timeline_value};
         const VkSubmitInfo later = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .pNext = &values, .waitSemaphoreCount = 1, .pWaitSemaphores = &timeline, .pWaitDstStageMask = &WAIT};
         Check(vkQueueSubmit(queue, 1, &later, VK_NULL_HANDLE), "vkQueueSubmit (waits)");
      }
      record(swapchain.images[index]);
      submit_start = GetTickCount64();
      Submit(queue, commands, acquired, swapchain.rendered[index], fence);
      submit_start = 0;
      if (modern)
      {
         const VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = timeline, .value = timeline_value};
         Check(vkSignalSemaphore(device, &signal), "vkSignalSemaphore");
      }
      WaitAndReset(fence);
      Present(queue, swapchain.handle, index, swapchain.rendered[index]);
   };

   WatchStdin();

   constexpr const char* STEPS[] = {"Luma off", "nothing done", "passes before a draw", "passes after a draw", "skipped calls", "a replaced draw", "calls run twice",
      "a replaced dispatch", "tagged images", "refused passes", "a resize", "another resize", "helpers", "an LOD bias", "samplers switched off", "other push constants", "an occlusion query", "a queue without graphics", "the game's draw with other descriptors", "several threads", "the last step"};
   static_assert(std::size(STEPS) == size_t(Step::Count));
   const auto compare_image = [&](const std::string& what, const std::byte* data, VkFormat format, float tolerance, const auto& get_wanted) {
      const bool is_unorm = format == VK_FORMAT_R8G8B8A8_UNORM;
      std::string wrong;
      size_t wrong_count = 0;
      for (uint32_t y = 0; y < TARGET_SIZE; y++)
      {
         for (uint32_t x = 0; x < TARGET_SIZE; x++)
         {
            Color wanted = get_wanted(x, y), found = {};
            for (size_t channel = 0; channel < 4; channel++)
            {
               const size_t index = (size_t(y) * TARGET_SIZE + x) * 4 + channel;
               found[channel] = is_unorm ? float(reinterpret_cast<const uint8_t*>(data)[index]) / 255.f : XMConvertHalfToFloat(reinterpret_cast<const uint16_t*>(data)[index]);
               if (is_unorm) // Luma converts its copy to the game's format
                  wanted[channel] = std::clamp(wanted[channel], 0.f, 1.f);
            }
            if (std::equal(found.begin(), found.end(), wanted.begin(), [&](float a, float b) { return std::abs(a - b) <= (is_unorm ? 1.01f / 255.f : tolerance); }))
               continue;
            if (wrong_count++ == 0)
            {
               char text[256];
               snprintf(text, sizeof(text), "(%u, %u) is %g %g %g %g instead of %g %g %g %g", x, y, found[0], found[1], found[2], found[3], wanted[0], wanted[1], wanted[2], wanted[3]);
               wrong = text;
            }
         }
      }
      Report(wrong_count == 0, what, wrong_count ? std::to_string(wrong_count) + " texels, " + wrong : "");
   };
   const auto compare = [&](const char* name) {
      for (size_t i = 0; i < images.size(); i++)
      {
         // Everything is exact in 16 bits but what the samplers filter
         compare_image(std::string(name) + ", " + NAMES[i], readback.data + IMAGE_BYTES * i, images[i].format, i == 7 ? 0.02f : 0.f, [&](uint32_t x, uint32_t y) {
            Color wanted = {0.25f, 0.25f, 0.25f, 0.25f};
            for (size_t channel = 0; channel < 4 && (i == 5 || i == 6); channel++)
               wanted[channel] += CONSTANTS[0][channel] + OTHER_TINT[channel] * (i == 5 ? 2.f : 4.f);
            for (size_t channel = 0; channel < 4 && i >= 8; channel++)
               wanted[channel] += (CONSTANTS[0][channel] * 0.25f + OTHER_TINT[channel] * 0.125f) * (i == 8 ? 2.f : 1.f);
            switch (i)
            {
            case 0: return expected.GetScene(x, y);
            case 1: return expected.GetFilled(x, y);
            case 2: return expected.GetReplaced(x, y);
            case 3: return expected.GetReplacedSecond(x, y);
            case 7: return expected.GetSampled(y);
            default: return wanted;
            }
         });
      }
   };

   // Own images, cleared, filled and read on a queue without graphics, before the frame
   const auto run_async = [&] {
      const Image async_source = CreateImage(TARGET_SIZE, 1, FORMAT, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
      const Image async_filled = CreateImage(TARGET_SIZE, 1, FORMAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
      const Buffer async_readback = CreateBuffer(IMAGE_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      const VkDescriptorSet set = AllocateSet(pool, images_layout);
      const VkDescriptorImageInfo async_source_info = {.imageView = async_source.view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                  async_filled_info = {.imageView = async_filled.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
      const VkWriteDescriptorSet async_writes[] = {write_image(set, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, async_source_info),
         write_image(set, 3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, async_filled_info)};
      vkUpdateDescriptorSets(device, 2, async_writes, 0, nullptr);
      const VkCommandBuffer async_commands = AllocateCommands(CreateCommandPool(compute_family));
      Begin(async_commands);
      constexpr VkClearColorValue ZERO = {}, HALF = {{0.5f, 0.5f, 0.5f, 0.5f}};
      Transition(async_commands, async_source.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      vkCmdClearColorImage(async_commands, async_source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &HALF, 1, &COLOR_RANGE);
      Transition(async_commands, async_source.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
      Transition(async_commands, async_filled.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdClearColorImage(async_commands, async_filled.image, VK_IMAGE_LAYOUT_GENERAL, &ZERO, 1, &COLOR_RANGE);
      Transition(async_commands, async_filled.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
      vkCmdBindPipeline(async_commands, VK_PIPELINE_BIND_POINT_COMPUTE, fill_pipeline);
      bind(async_commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, set, 0, {{0.f, 0.f}, {0.f, 0.f}, OTHER_TINT});
      vkCmdDispatch(async_commands, TARGET_SIZE / 16, TARGET_SIZE / 8, 1);
      constexpr float RIGHT[] = {32.f, 0.f};
      vkCmdPushConstants(async_commands, layout, STAGES, 0, sizeof(RIGHT), RIGHT);
      vkCmdDispatch(async_commands, TARGET_SIZE / 16, TARGET_SIZE / 8, 1);
      ReadBack(async_commands, async_filled, VK_IMAGE_LAYOUT_GENERAL, async_readback, 0);
      End(async_commands);
      submit_and_wait(async_queue, {&async_commands, 1});
      compare_image("the queue without graphics, its image", async_readback.data, FORMAT, 0.f, [](uint32_t, uint32_t) {
         Color wanted = CONSTANTS[0];
         for (size_t channel = 0; channel < 4; channel++)
            wanted[channel] += OTHER_TINT[channel] * 0.5f;
         return wanted;
      });
   };

   // The scene's pass on several threads at once, each with its own command buffer and targets, all submitted together before the frame
   const auto run_threads = [&] {
      const Buffer threads_readback = CreateBuffer(IMAGE_BYTES * RECORDING_THREADS, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
      std::vector<Pass> passes;
      std::vector<VkCommandBuffer> recorded;
      for (uint32_t i = 0; i < RECORDING_THREADS; i++)
      {
         const Image target = CreateImage(TARGET_SIZE, 1, target_format, TARGET);
         passes.push_back(CreatePass({target}, CreateImage(TARGET_SIZE, 1, DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT), 1, true, CLEAR));
         recorded.push_back(AllocateCommands(CreateCommandPool(family)));
      }
      std::latch start(RECORDING_THREADS);
      {
         std::vector<std::jthread> threads;
         for (uint32_t i = 0; i < RECORDING_THREADS; i++)
         {
            threads.emplace_back([&, i] {
               start.arrive_and_wait();
               Begin(recorded[i]);
               for (uint32_t scene = 0; scene < RECORDED_SCENES; scene++)
                  record_scene(recorded[i], passes[i]);
               ReadBack(recorded[i], passes[i].colors[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, threads_readback, IMAGE_BYTES * i);
               End(recorded[i]);
            });
         }
      }
      submit_and_wait(queue, recorded);
      for (uint32_t i = 0; i < RECORDING_THREADS; i++)
         compare_image("thread " + std::to_string(i) + ", its scene", threads_readback.data + IMAGE_BYTES * i, target_format, 0.f, [&](uint32_t x, uint32_t y) { return expected.GetScene(x, y); });
   };

   // What the module patched in the bytecode of the game's shaders
   const Image patched_target = CreateImage(TARGET_SIZE, 1, FORMAT, TARGET);
   const Pass patched_pass = CreatePass({patched_target}, {}, 1, true, 0.f);
   std::vector<VkPipeline> patched_pipelines;
   for (const char* name : PATCHED_SHADERS)
      patched_pipelines.push_back(CreatePipeline(layout, patched_pass, 0, name, Depth::None, false));
   if (has_inline_code) // RULE_SHADER again
      patched_pipelines.push_back(CreatePipeline(layout, patched_pass, 0, PATCHED_SHADERS[RULE_SHADER], Depth::None, false, false));
   const Buffer patched_readback = CreateBuffer(IMAGE_BYTES * patched_pipelines.size(), VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   const VkCommandBuffer patched_commands = AllocateCommands(command_pool);
   const auto draw_patched = [&] {
      Begin(patched_commands);
      for (size_t i = 0; i < patched_pipelines.size(); i++)
      {
         BeginPass(patched_commands, patched_pass);
         vkCmdBindPipeline(patched_commands, VK_PIPELINE_BIND_POINT_GRAPHICS, patched_pipelines[i]);
         set_state(patched_commands, WHOLE);
         bind(patched_commands, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, draw_set, 0, FULL_QUAD);
         vkCmdDrawIndexed(patched_commands, 6, 1, 0, 0, 0);
         EndPass(patched_commands, patched_pass);
         ReadBack(patched_commands, patched_target, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, patched_readback, IMAGE_BYTES * i);
      }
      End(patched_commands);
      submit_and_wait(queue, {&patched_commands, 1});
   };
   const auto run_patched = [&](const std::string& when, bool patched, bool with_async) {
      draw_patched();
      for (size_t i = 0; i < patched_pipelines.size(); i++)
      {
         constexpr size_t FLOOR_SHADER = 3; // Without the patch it isn't finite, which no comparison takes
         if ((i == ASYNC_SHADER && patched && !with_async) || (i == FLOOR_SHADER && !patched))
            continue;
         const bool is_inline = i == std::size(PATCHED_SHADERS);
         const size_t shader = is_inline ? RULE_SHADER : i;
         const bool changed = shader == RULE_SHADER ? upgraded : patched; // The rules' change stays while Luma is off
         compare_image(when + ", " + PATCHED_SHADERS[shader] + (is_inline ? " without a module" : ""), patched_readback.data + IMAGE_BYTES * i, FORMAT, 0.0005f, [&](uint32_t x, uint32_t y) {
            const float u = (float(x) + 0.5f) / TARGET_SIZE, v = (float(y) + 0.5f) / TARGET_SIZE;
            Color wanted = {u * 2.f - 0.5f, v * 2.f - 0.5f, 1.5f - u * 2.f, u + v - 0.5f};
            if (i == FLOOR_SHADER && x < 4)
               wanted = {INFINITY, 0.f, 0.f, INFINITY};
            for (size_t channel = 0; channel < 4 && changed; channel++)
            {
               float& value = wanted[channel];
               switch (shader)
               {
               case 0:
               case ASYNC_SHADER: value = std::clamp(value, 0.f, 1.f); break;
               case 1: value = std::floor(std::clamp(value, 0.f, 1.f) * 255.f + 0.5f) / 255.f; break;
               case 2: value = std::clamp(value, 0.f, channel == 3 ? 1.f : INFINITY); break;
               case FLOOR_SHADER:
               case RULE_SHADER: value = std::clamp(value, 0.f, 65024.f); break;
               default: break;
               }
            }
            return wanted;
         });
      }
   };

   // Luma compiles its shaders before the first frame, or in the background of the first ones
   const uint64_t start = GetTickCount64();
   while (luma && !is_ready() && GetTickCount64() - start < 30000)
      draw_frame();
   if (luma)
   {
      Report(is_ready(), "the module's shaders");
      get_errors(); // Its passes had nothing to draw with until then
   }
   run_patched(luma ? "patched in their creation" : "without Luma", luma, false);
   // Luma's jobs only get what the game's threads leave: with a build next to the test that's seconds
   for (const uint64_t patch_start = GetTickCount64(); luma && !is_patched() && GetTickCount64() - patch_start < 30000; draw_frame())
   {
      set_step(int(Step::Idle));
      draw_patched();
   }
   if (luma)
      Report(is_patched(), "the patch of a job is in a pipeline");
   for (int i = 0; i < int(Step::Count) && !(i > 0 && !luma); i++)
   {
      const Step step = Step(i);
      if (step == Step::Async && !has_async_queue)
         continue;
      if (luma)
         set_step(i);
      if (step == Step::Resize || step == Step::Resized)
      {
         swapchain.Create(step == Step::Resize ? 192 : 224, 90);
         expected.passes = false; // Luma forgot them, as their size may be the output's
         expected.sized = step == Step::Resize ? 192 : 224;
      }
      if (step == Step::Bias)
         create_immutable();
      expected.step = step;
      expected.luma = luma && step != Step::Off;
      expected.immutable = immutable_pipeline != VK_NULL_HANDLE;
      expected.bias = step == Step::Bias ? -1.f : 0.f;
      if (step == Step::Passes || step == Step::After || step == Step::Original || step == Step::Threads || step == Step::Last)
      {
         expected.passes = true;
         expected.after = step == Step::After;
      }
      if (step == Step::Async)
         run_async();
      if (step == Step::Off || step == Step::Last)
      {
         run_patched(STEPS[i], luma && step == Step::Last, true);
         if (luma)
            set_step(i); // The module counts what the frame does
      }
      if (step == Step::Threads)
         run_threads();
      draw_frame();
      compare(STEPS[i]);
      if (step == Step::Query)
      {
         uint32_t samples = 0;
         Check(vkGetQueryPoolResults(device, queries, 0, 1, sizeof(samples), &samples, sizeof(samples), VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
         Report(samples > 0, "the occlusion query counts its draw");
      }
      if (luma)
      {
         const std::string errors = get_errors();
         Report(errors.empty(), std::string(STEPS[i]) + ", the module's checks", errors);
      }
   }
   if (luma)
   {
      for (bool running = run_readbacks(true), last = false; !last; last = !running, running = run_readbacks(false))
      {
         set_step(int(Step::Last));
         draw_frame();
      }
      const std::string errors = get_errors();
      Report(errors.empty(), "each readback gets its own result", errors);
      const std::string trace_errors = test_trace(device);
      Report(trace_errors.empty(), "the debug draw, the statistics and the readbacks where no call of the app gets them", trace_errors);
   }
   printf("ready, %d failures\n", failures);
   fflush(stdout);
   while (!quit && luma)
   {
      if (set_step)
         set_step(int(Step::Last));
      draw_frame();
   }
   if (luma)
   {
      compare("after Check.py");
      const std::string errors = get_errors();
      Report(errors.empty(), "after Check.py, the module's checks", errors);
   }
   DestroyDevice(swapchain.handle);
   if (const int alive = luma ? get_alive() : 0; luma)
      Report(alive == 0, "every destruction is told", alive ? std::to_string(alive) + " objects left" : "");
   EndApp();
}
