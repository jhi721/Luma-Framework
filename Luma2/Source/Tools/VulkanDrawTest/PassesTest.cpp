// Luma's passes with storage and typed buffers, a depth, samplers of the caller's and MSAA resolves (Passes.cpp), against what the CPU computes for them.
// A case's passes run before the first draw of a pass of this app's, once in a render pass and once with dynamic rendering. Its two draws, which test
// depth and stencil, prove that the pass and the state came back. The validation layer checks the layouts and the barriers.
// Usage: PassesTest.exe nvidia|amd <the module's vulkan-1.dll>|plain [copied]. Presents the last case until its stdin closes.
// plain: without Luma, on the system's Vulkan. What is wrong there too is the app's or the driver's. Where a pass of Luma's would leave the app's
// pass and enter it again, the app does.
// copied: the depth the draws are tested against is copied from a buffer rather than drawn. AMD's Radeon (integrated) had the right depth in
// the image then, and yet rejected draws in front of it.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <Windows.h>

#include <DirectXPackedVector.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "PassesCases.hpp"

using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;

namespace {
// clang-format off
#define VK_PASSES_FUNCTIONS(X) X(vkCmdBeginRendering) X(vkCmdEndRendering) X(vkCmdSetDepthTestEnable) X(vkCmdSetDepthWriteEnable) X(vkCmdSetDepthCompareOp)
// clang-format on
VK_PASSES_FUNCTIONS(DECLARE)

constexpr uint32_t SIZE = PASS_SIZE;
constexpr VkFormat COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT_S8_UINT;
constexpr VkImageAspectFlags DEPTH_ASPECTS = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
constexpr VkImageLayout DEPTH_LAYOUT = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
constexpr VkRect2D AREA = {{0, 0}, {SIZE, SIZE}};
constexpr uint32_t STENCIL = 0x5A;
constexpr uint32_t SAMPLES = 4;
constexpr float TOLERANCE = 0.005f; // Relative above 1. Half floats, a linear filter's weights and pow.

using Color = std::array<float, 4>;

struct Push
{
   Color color;
   float depth;
};

// Of SamplesCS's buffer, a multiple of a vector there
struct alignas(16) SampleTexel
{
   Color color;
   float depth;
};

// The app's two draws: over the rows from `first_row` on, nearer than what's there
struct GameDraw
{
   Push push;
   uint32_t first_row;
};

constexpr std::array<GameDraw, 2> DRAWS = {{{{{0.75f, 0.f, 0.f, 1.f}, 0.5f}, PASS_ROWS}, {{{0.f, 0.75f, 0.f, 1.f}, 0.25f}, PASS_ROWS + 2}}};
constexpr Color CLEARED = {-1.f, -1.f, -1.f, -1.f};

// ---- What the shaders read, as Passes.hlsl's SamplesPS and this app's uploads make it ----

float GetDepth(uint32_t x)
{
   return (float(x) + 0.5f) / SIZE;
}

Color GetSampleColor(uint32_t x, uint32_t y, uint32_t sample)
{
   return {(x + sample * 3) % 5 == 0 ? 16.f : float(sample) * 0.25f, float((y + sample) % 4) * 0.5f, (x + y + sample) % 6 == 0 ? -2.f : 0.125f, float(x + sample * 4) / 64.f};
}

float GetSampleDepth(uint32_t x, uint32_t y, uint32_t sample)
{
   return (float((x * 3 + y * 5 + sample * 7) % 16) + 0.5f) / 16.f;
}

constexpr std::array<float, 4> SOURCE = {0.f, 0.25f, 1.f, 0.5f}; // From left to right
constexpr float EXPOSURE = 0.5f;

// ---- What a frame must leave ----

struct Frame
{
   std::array<Color, SIZE * SIZE> target, output, resolved;
   std::array<float, SIZE * SIZE> depth;
   std::vector<std::byte> data;
};

void Put(std::vector<std::byte>& data, size_t offset, const auto& value)
{
   memcpy(data.data() + offset, &value, sizeof(value));
}

std::vector<std::byte> CreateData()
{
   std::vector<std::byte> data(DATA_SIZE, std::byte(0xCD));
   for (uint32_t i = 0; i < PASS_ELEMENTS; i++)
   {
      Put(data, ITEMS.offset + i * 32, std::array{1.f + float(i) / 256.f, 9.f, 9.f, 9.f});
      Put(data, ITEMS.offset + i * 32 + 16, std::array{i * 3, 9u, 9u, 9u});
      Put(data, RAW.offset + i * 4, PASS_ELEMENTS - 1 - i);
      Put(data, TEXELS.offset + i * 4, std::array{uint8_t(i), uint8_t(255), uint8_t(0), uint8_t(51)});
      Put(data, NUMBERS.offset + i * 4, i ^ 0x55);
   }
   return data;
}

void RunBuffers(Frame& frame, bool draw)
{
   for (uint32_t i = 0; i < PASS_ELEMENTS; i++)
   {
      const uint32_t number = i ^ 0x55;
      const Color texel = {float(i) / 255.f, 1.f, 0.f, 0.2f};
      const Color read = {1.f + float(i) / 256.f, float(PASS_ELEMENTS - 1 - i) / 256.f, texel[0], float(number) / 256.f};
      if (draw)
         frame.target[i] = read;
      for (size_t channel = 0; channel < 4; channel++)
      {
         frame.output[i][channel] = read[channel] * 0.5f;
         Put(frame.data, WRITTEN_TEXELS.offset + i * 16 + channel * 4, texel[channel] * 2.f);
      }
      Put(frame.data, WRITTEN_ITEMS.offset + i * 4, i * 6 + PASS_ELEMENTS);
      Put(frame.data, WRITTEN_RAW.offset + i * 4, number + PASS_ELEMENTS);
   }
}

// Over the first rows, at PASS_DEPTH, where it's nearer
void RunDepth(Frame& frame, bool write, const std::function<Color(size_t)>& get_color)
{
   for (size_t i = 0; i < PASS_ELEMENTS; i++)
   {
      if (PASS_DEPTH >= frame.depth[i])
         continue;
      frame.target[i] = get_color(i);
      if (write)
         frame.depth[i] = PASS_DEPTH;
   }
}

float Sample(float u, bool linear, const std::function<int(int)>& address)
{
   const float position = u * float(SOURCE.size()) - (linear ? 0.5f : 0.f);
   const int first = int(std::floor(position));
   const float weight = linear ? position - float(first) : 0.f;
   return std::lerp(SOURCE[address(first)], SOURCE[address(first + 1)], weight);
}

int Clamp(int texel)
{
   return std::clamp(texel, 0, int(SOURCE.size()) - 1);
}

int Repeat(int texel)
{
   return (texel + 64) % int(SOURCE.size());
}

int Mirror(int texel)
{
   const int period = (texel + 64) % (2 * int(SOURCE.size()));
   return period < int(SOURCE.size()) ? period : 2 * int(SOURCE.size()) - 1 - period;
}

void RunSamplers(std::array<Color, SIZE * SIZE>& target, bool draw)
{
   for (size_t i = 0; i < PASS_ELEMENTS; i++)
   {
      const float u = (float(i % SIZE) + 0.5f) / SIZE * 3.f - 1.f;
      const float repeated = Sample(u, true, &Repeat), clamped = Sample(u, false, &Clamp);
      target[i] = {draw ? repeated : clamped, draw ? clamped : repeated, Sample(u, false, &Mirror), 1.f};
   }
}

// Core/Luma_MSAAResolve_PS.hlsl's variants
Color Resolve(PassCase resolve, uint32_t x, uint32_t y)
{
   const float gamma = resolve == PassCase::ResolveGamma ? 2.2f : 1.f;
   std::array<float, 3> exposure = {1.f, 1.f, 1.f};
   if (resolve == PassCase::ResolveExposure)
      exposure.fill(EXPOSURE);
   else if (resolve == PassCase::ResolveConstants)
      std::copy_n(PASS_EXPOSURE.begin() + 4, 3, exposure.begin());
   constexpr std::array<std::array<float, 2>, SAMPLES> POSITIONS = {{{-0.125f, -0.375f}, {0.375f, -0.125f}, {-0.375f, 0.125f}, {0.125f, 0.375f}}};
   constexpr float RADIUS = 1.5f, PI = 3.14159265f;
   const int reach = resolve == PassCase::ResolveFilter ? 1 : 0;
   Color color = {};
   float weights = 0.f;
   for (int dy = -reach; dy <= reach; dy++)
   {
      for (int dx = -reach; dx <= reach; dx++)
      {
         const int px = int(x) + dx, py = int(y) + dy;
         if (px < 0 || py < 0 || px >= int(SIZE) || py >= int(SIZE))
            continue;
         for (uint32_t sample = 0; sample < SAMPLES; sample++)
         {
            const Color loaded = GetSampleColor(px, py, sample);
            const float distance = std::hypot(float(dx) + POSITIONS[sample][0], float(dy) + POSITIONS[sample][1]) / RADIUS;
            if (reach && distance >= 1.f)
               continue;
            float window = 1.f;
            if (reach)
               window = 0.35875f + 0.48829f * std::cos(PI * distance) + 0.14128f * std::cos(2.f * PI * distance) + 0.01168f * std::cos(3.f * PI * distance);
            std::array<float, 3> linear;
            float largest = 0.f;
            for (size_t i = 0; i < 3; i++)
            {
               linear[i] = std::pow(std::max(loaded[i], 0.f), gamma);
               largest = std::max(largest, linear[i] * exposure[i]);
            }
            const float weight = window / (1.f + largest);
            for (size_t i = 0; i < 3; i++)
               color[i] += linear[i] * weight;
            weights += weight;
         }
      }
   }
   for (size_t i = 0; i < 3; i++)
      color[i] = std::pow(color[i] / weights, 1.f / gamma);
   const float first = GetSampleColor(x, y, 0)[3], last = GetSampleColor(x, y, SAMPLES - 1)[3];
   color[3] = resolve == PassCase::ResolveExposure ? first : (first + last) / 2.f; // They rise evenly
   return color;
}

float ResolveDepth(PassCase resolve, uint32_t x, uint32_t y)
{
   float depth = GetSampleDepth(x, y, 0);
   for (uint32_t sample = 1; sample < SAMPLES && resolve != PassCase::ResolveDepthFirst; sample++)
      depth = resolve == PassCase::ResolveDepthMin ? std::min(depth, GetSampleDepth(x, y, sample)) : std::max(depth, GetSampleDepth(x, y, sample));
   return depth;
}

void RunCase(Frame& frame, PassCase pass)
{
   const auto each = [](const auto& run) {
      for (uint32_t i = 0; i < SIZE * SIZE; i++)
         run(i, i % SIZE, i / SIZE);
   };
   const auto read_depth = [&](size_t i) { return Color{frame.depth[i], 0.f, 0.f, 1.f}; };
   switch (pass)
   {
   case PassCase::BuffersDraw:
   case PassCase::BuffersDispatch: RunBuffers(frame, pass == PassCase::BuffersDraw); break;
   case PassCase::DepthTest:
   case PassCase::DepthWrite: RunDepth(frame, pass == PassCase::DepthWrite, [](size_t) { return PASS_COLOR; }); break;
   case PassCase::DepthRead: RunDepth(frame, false, read_depth); break;
   case PassCase::DepthOnly: std::fill_n(frame.depth.begin(), PASS_ELEMENTS, PASS_DEPTH); break;
   case PassCase::LumaDepth: // From 1 on the left to 0
      for (size_t i = 0; i < PASS_ELEMENTS; i++)
         frame.target[i] = PASS_DEPTH > 1.f - GetDepth(i % SIZE) ? PASS_COLOR : frame.target[i];
      break;
   case PassCase::SamplersDraw: RunSamplers(frame.target, true); break;
   case PassCase::SamplersDispatch: RunSamplers(frame.output, false); break;
   case PassCase::Resolve:
   case PassCase::ResolveExposure:
   case PassCase::ResolveConstants:
   case PassCase::ResolveGamma:
   case PassCase::ResolveFilter: each([&](uint32_t i, uint32_t x, uint32_t y) { frame.target[i] = Resolve(pass, x, y); }); break;
   case PassCase::ResolveDepthFirst:
   case PassCase::ResolveDepthMin:
   case PassCase::ResolveDepthMax: each([&](uint32_t i, uint32_t x, uint32_t y) { frame.depth[i] = ResolveDepth(pass, x, y); }); break;
   case PassCase::Copy: each([&](uint32_t i, uint32_t x, uint32_t y) { frame.resolved[i] = Resolve(PassCase::Resolve, x, y); }); break;
   case PassCase::CopyOff:
      each([&](uint32_t i, uint32_t x, uint32_t y) {
         frame.resolved[i] = {};
         for (uint32_t sample = 0; sample < SAMPLES; sample++)
         {
            for (size_t channel = 0; channel < 4; channel++)
               frame.resolved[i][channel] += GetSampleColor(x, y, sample)[channel] / SAMPLES;
         }
      });
      break;
   case PassCase::Last:
      for (const PassCase part : {PassCase::ResolveDepthMin, PassCase::BuffersDraw, PassCase::BuffersDispatch, PassCase::DepthRead, PassCase::SamplersDraw})
         RunCase(frame, part);
      break;
   default: break;
   }
}

Frame GetWanted(PassCase pass, const std::vector<std::byte>& data)
{
   Frame frame = {.data = data};
   for (std::array<Color, SIZE* SIZE>* const image : {&frame.target, &frame.output, &frame.resolved})
      image->fill(CLEARED);
   for (uint32_t i = 0; i < SIZE * SIZE; i++)
      frame.depth[i] = GetDepth(i % SIZE);
   RunCase(frame, pass);
   for (const auto& [push, first_row] : DRAWS)
   {
      for (uint32_t i = first_row * SIZE; i < SIZE * SIZE; i++)
      {
         if (push.depth >= frame.depth[i])
            continue;
         frame.target[i] = push.color;
         frame.depth[i] = push.depth;
      }
   }
   return frame;
}

// ---- The app's objects ----

struct Target
{
   PassImage image;
   VkImageView view = VK_NULL_HANDLE;
};

Target CreateTarget(VkFormat format, VkImageUsageFlags usage, VkImageLayout layout, VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, uint32_t size = SIZE)
{
   VkImageCreateInfo info = GetImageInfo(size, size, format, usage);
   info.samples = samples;
   const VkImage image = CreateBoundImage(info);
   const bool is_depth = (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
   const VkImageAspectFlags aspects = !is_depth ? VK_IMAGE_ASPECT_COLOR_BIT : (format == DEPTH_FORMAT ? DEPTH_ASPECTS : VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT));
   return {.image = {.image = image, .format = format, .usage = usage, .layout = layout, .samples = samples, .size = size}, .view = CreateView(image, format, aspects)};
}

VkRenderPass CreatePass()
{
   const VkAttachmentDescription attachments[] = {{.format = COLOR_FORMAT,
                                                     .samples = VK_SAMPLE_COUNT_1_BIT,
                                                     .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                                     .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                                     .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                                     .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
      {.format = DEPTH_FORMAT,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = DEPTH_LAYOUT,
         .finalLayout = DEPTH_LAYOUT}};
   constexpr VkAttachmentReference COLOR = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, DEPTH = {1, DEPTH_LAYOUT};
   const VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &COLOR, .pDepthStencilAttachment = &DEPTH};
   const VkRenderPassCreateInfo info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2, .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &subpass};
   return CREATE(RenderPass, info);
}

struct Scene
{
   Target target, depth, output, source, exposure, samples, sample_depths, resolved;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkRenderPass pass = VK_NULL_HANDLE;
   VkFramebuffer framebuffer = VK_NULL_HANDLE;
   std::array<VkPipeline, 2> draws = {}; // In the render pass, and with dynamic rendering
   VkPipeline fill = VK_NULL_HANDLE; // The images with samples
   VkPipeline fill_depth = VK_NULL_HANDLE;
   VkPipeline read_samples = VK_NULL_HANDLE;
   VkPipelineLayout read_layout = VK_NULL_HANDLE;
   VkDescriptorSet read_set = VK_NULL_HANDLE;
   Buffer data, unusable, upload, readback, samples_readback;
   bool filled = false;
};

constexpr VkDeviceSize COLOR_SIZE = SIZE * SIZE * 8, DEPTH_SIZE = SIZE * SIZE * 4;
constexpr VkDeviceSize OUTPUT_AT = COLOR_SIZE, RESOLVED_AT = COLOR_SIZE * 2, DEPTH_AT = COLOR_SIZE * 3, STENCIL_AT = DEPTH_AT + DEPTH_SIZE;
constexpr VkDeviceSize SOURCE_AT = DEPTH_SIZE, SOURCE_SIZE = SOURCE.size() * SOURCE.size() * 8;

Scene CreateScene()
{
   constexpr VkImageUsageFlags SAMPLED = VK_IMAGE_USAGE_SAMPLED_BIT, FROM = VK_IMAGE_USAGE_TRANSFER_SRC_BIT, TO = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
   constexpr VkImageUsageFlags TARGET = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, DEPTH = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
   constexpr VkBufferUsageFlags IN_SHADERS = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
   Scene scene = {.target = CreateTarget(COLOR_FORMAT, TARGET | FROM | TO, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL),
      .depth = CreateTarget(DEPTH_FORMAT, DEPTH | SAMPLED | FROM | TO, DEPTH_LAYOUT),
      .output = CreateTarget(COLOR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT | FROM | TO, VK_IMAGE_LAYOUT_GENERAL),
      .source = CreateTarget(COLOR_FORMAT, SAMPLED | TO, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_SAMPLE_COUNT_1_BIT, uint32_t(SOURCE.size())),
      .exposure = CreateTarget(COLOR_FORMAT, SAMPLED | TO, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_SAMPLE_COUNT_1_BIT, 1),
      .samples = CreateTarget(COLOR_FORMAT, TARGET | SAMPLED | FROM, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_SAMPLE_COUNT_4_BIT),
      .sample_depths = CreateTarget(VK_FORMAT_D32_SFLOAT, DEPTH | SAMPLED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL, VK_SAMPLE_COUNT_4_BIT),
      .resolved = CreateTarget(COLOR_FORMAT, TARGET | FROM | TO, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL),
      .layout = CreatePipelineLayout({}, {VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)}),
      .pass = CreatePass(),
      .data = CreateBuffer(DATA_SIZE, IN_SHADERS),
      .unusable = CreateBuffer(DATA_SIZE, TO),
      .upload = CreateBuffer(SOURCE_AT + SOURCE_SIZE, VK_BUFFER_USAGE_TRANSFER_SRC_BIT),
      .readback = CreateBuffer(STENCIL_AT + SIZE * SIZE, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true),
      .samples_readback = CreateBuffer(SAMPLES * SIZE * SIZE * sizeof(SampleTexel), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true)};
   const VkImageView views[] = {scene.target.view, scene.depth.view};
   scene.framebuffer = CreateFramebuffer(scene.pass, SIZE, SIZE, views);

   const VkPipelineShaderStageCreateInfo vertex = GetStage(VK_SHADER_STAGE_VERTEX_BIT, LoadShader("PassesVS"), "PassesVS");
   const VkPipelineShaderStageCreateInfo pixel = GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("PassesPS"), "PassesPS");
   constexpr VkStencilOpState EQUAL = {.compareOp = VK_COMPARE_OP_EQUAL, .compareMask = 0xFF};
   constexpr VkDynamicState DYNAMIC[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
      VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP};
   for (const bool dynamic : {false, true})
   {
      const VkPipelineRenderingCreateInfo rendering = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
         .colorAttachmentCount = 1,
         .pColorAttachmentFormats = &COLOR_FORMAT,
         .depthAttachmentFormat = DEPTH_FORMAT,
         .stencilAttachmentFormat = DEPTH_FORMAT};
      GraphicsPipelineState state(scene.layout, dynamic ? VK_NULL_HANDLE : scene.pass, vertex, pixel);
      state.info.pNext = dynamic ? &rendering : nullptr;
      state.depth_stencil.stencilTestEnable = VK_TRUE;
      state.depth_stencil.front = state.depth_stencil.back = EQUAL;
      if (!dynamic)
      {
         state.depth_stencil.depthTestEnable = state.depth_stencil.depthWriteEnable = VK_TRUE;
         state.depth_stencil.depthCompareOp = VK_COMPARE_OP_LESS;
      }
      state.dynamic.dynamicStateCount = dynamic ? 6 : 3;
      state.dynamic.pDynamicStates = DYNAMIC;
      scene.draws[dynamic] = state.Create();
   }

   constexpr VkPipelineRenderingCreateInfo RENDERING = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
      .colorAttachmentCount = 1,
      .pColorAttachmentFormats = &COLOR_FORMAT,
      .depthAttachmentFormat = VK_FORMAT_D32_SFLOAT};
   GraphicsPipelineState fill(scene.layout, VK_NULL_HANDLE, vertex, GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("SamplesPS"), "SamplesPS"));
   fill.info.pNext = &RENDERING;
   fill.multisample.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
   fill.depth_stencil.depthTestEnable = fill.depth_stencil.depthWriteEnable = VK_TRUE;
   fill.depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
   scene.fill = fill.Create();

   constexpr VkPipelineRenderingCreateInfo DEPTH_RENDERING = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .depthAttachmentFormat = DEPTH_FORMAT, .stencilAttachmentFormat = DEPTH_FORMAT};
   GraphicsPipelineState fill_depth(scene.layout, VK_NULL_HANDLE, vertex, GetStage(VK_SHADER_STAGE_FRAGMENT_BIT, LoadShader("PassesDepthPS"), "PassesDepthPS"));
   fill_depth.info.pNext = &DEPTH_RENDERING;
   fill_depth.blend.attachmentCount = 0;
   fill_depth.depth_stencil.depthTestEnable = fill_depth.depth_stencil.depthWriteEnable = VK_TRUE;
   fill_depth.depth_stencil.depthCompareOp = VK_COMPARE_OP_ALWAYS;
   scene.fill_depth = fill_depth.Create();

   constexpr VkDescriptorSetLayoutBinding BINDINGS[] = {{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT},
      {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
   constexpr VkDescriptorPoolSize SIZES[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
   const VkDescriptorSetLayout set_layout = CreateSetLayout(BINDINGS);
   scene.read_layout = CreatePipelineLayout({&set_layout, 1});
   scene.read_samples = CreateComputePipeline(scene.read_layout, LoadShader("SamplesCS"), "SamplesCS");
   scene.read_set = AllocateSet(CreateSetPool(1, SIZES), set_layout);
   const VkDescriptorImageInfo images[] = {{.imageView = scene.samples.view, .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
      {.imageView = scene.sample_depths.view, .imageLayout = scene.sample_depths.image.layout}};
   const VkDescriptorBufferInfo buffer = {scene.samples_readback.buffer, 0, VK_WHOLE_SIZE};
   const VkWriteDescriptorSet writes[] = {
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = scene.read_set, .dstBinding = 0, .descriptorCount = 2, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = images},
      {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = scene.read_set, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer}};
   vkUpdateDescriptorSets(device, uint32_t(std::size(writes)), writes, 0, nullptr);

   std::vector<float> depths;
   for (uint32_t i = 0; i < SIZE * SIZE; i++)
      depths.push_back(GetDepth(i % SIZE));
   memcpy(scene.upload.data, depths.data(), DEPTH_SIZE);
   std::vector<uint16_t> texels;
   for (size_t i = 0; i < SOURCE.size() * SOURCE.size(); i++)
      texels.insert(texels.end(), {XMConvertFloatToHalf(SOURCE[i % SOURCE.size()]), 0, 0, 0});
   memcpy(scene.upload.data + SOURCE_AT, texels.data(), SOURCE_SIZE);
   return scene;
}

void Clear(VkCommandBuffer commands, const Target& target, const Color& color)
{
   Transition(commands, target.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   const VkClearColorValue value = {{color[0], color[1], color[2], color[3]}};
   vkCmdClearColorImage(commands, target.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &COLOR_RANGE);
   Transition(commands, target.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, target.image.layout);
}

void SetRects(VkCommandBuffer commands, uint32_t first_row = 0)
{
   constexpr VkViewport VIEWPORT = {.width = SIZE, .height = SIZE, .maxDepth = 1.f};
   const VkRect2D scissor = {{0, int32_t(first_row)}, {SIZE, SIZE - first_row}};
   vkCmdSetViewport(commands, 0, 1, &VIEWPORT);
   vkCmdSetScissor(commands, 0, 1, &scissor);
}

VkRenderingAttachmentInfo GetAttachment(const Target& target, VkImageLayout layout, VkAttachmentLoadOp load)
{
   return {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = target.view, .imageLayout = layout, .loadOp = load, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
}

// What stays for all the frames
void Fill(VkCommandBuffer commands, const Scene& scene)
{
   Clear(commands, scene.exposure, {EXPOSURE, 0.f, 0.f, 0.f});
   const VkImage source = scene.source.image.image;
   Transition(commands, source, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
   const VkBufferImageCopy copy = {.bufferOffset = SOURCE_AT, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {uint32_t(SOURCE.size()), uint32_t(SOURCE.size()), 1}};
   vkCmdCopyBufferToImage(commands, scene.upload.buffer, source, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
   Transition(commands, source, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, scene.source.image.layout);

   Transition(commands, scene.samples.image.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
   Transition(commands, scene.sample_depths.image.image, VK_IMAGE_LAYOUT_UNDEFINED, DEPTH_LAYOUT, VK_IMAGE_ASPECT_DEPTH_BIT);
   const VkRenderingAttachmentInfo color = GetAttachment(scene.samples, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_CLEAR);
   const VkRenderingAttachmentInfo depth = GetAttachment(scene.sample_depths, DEPTH_LAYOUT, VK_ATTACHMENT_LOAD_OP_CLEAR);
   const VkRenderingInfo rendering = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = AREA, .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthAttachment = &depth};
   vkCmdBeginRendering(commands, &rendering);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, scene.fill);
   constexpr Push PUSH = {};
   vkCmdPushConstants(commands, scene.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PUSH), &PUSH);
   SetRects(commands);
   vkCmdDraw(commands, 3, 1, 0, 0);
   vkCmdEndRendering(commands);
   Transition(commands, scene.samples.image.image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   Transition(commands, scene.sample_depths.image.image, DEPTH_LAYOUT, scene.sample_depths.image.layout, VK_IMAGE_ASPECT_DEPTH_BIT);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, scene.read_samples);
   vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, scene.read_layout, 0, 1, &scene.read_set, 0, nullptr);
   vkCmdDispatch(commands, 1, 1, 1);
   Transition(commands, scene.samples.image.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, scene.samples.image.layout);
}

void CopyDepth(VkCommandBuffer commands, const Scene& scene)
{
   const VkImage depth = scene.depth.image.image;
   Transition(commands, depth, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, DEPTH_ASPECTS);
   constexpr VkClearDepthStencilValue CLEAR = {.stencil = STENCIL};
   constexpr VkImageSubresourceRange STENCIL_RANGE = {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
   vkCmdClearDepthStencilImage(commands, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &CLEAR, 1, &STENCIL_RANGE);
   constexpr VkBufferImageCopy DEPTH_COPY = {.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1}, .imageExtent = {SIZE, SIZE, 1}};
   vkCmdCopyBufferToImage(commands, scene.upload.buffer, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &DEPTH_COPY);
   Transition(commands, depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, DEPTH_LAYOUT, DEPTH_ASPECTS);
}

// As games make it
void DrawDepth(VkCommandBuffer commands, const Scene& scene)
{
   Transition(commands, scene.depth.image.image, VK_IMAGE_LAYOUT_UNDEFINED, DEPTH_LAYOUT, DEPTH_ASPECTS);
   VkRenderingAttachmentInfo depth_stencil = GetAttachment(scene.depth, DEPTH_LAYOUT, VK_ATTACHMENT_LOAD_OP_CLEAR);
   depth_stencil.clearValue.depthStencil = {1.f, STENCIL};
   const VkRenderingInfo rendering = {
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = AREA, .layerCount = 1, .pDepthAttachment = &depth_stencil, .pStencilAttachment = &depth_stencil};
   vkCmdBeginRendering(commands, &rendering);
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, scene.fill_depth);
   constexpr Push PUSH = {};
   vkCmdPushConstants(commands, scene.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(PUSH), &PUSH);
   SetRects(commands);
   vkCmdDraw(commands, 3, 1, 0, 0);
   vkCmdEndRendering(commands);
   Transition(commands, scene.depth.image.image, DEPTH_LAYOUT, DEPTH_LAYOUT, DEPTH_ASPECTS);
}

void BeginPass(VkCommandBuffer commands, const Scene& scene, bool dynamic)
{
   if (!dynamic)
   {
      const VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = scene.pass, .framebuffer = scene.framebuffer, .renderArea = AREA};
      vkCmdBeginRenderPass(commands, &begin, VK_SUBPASS_CONTENTS_INLINE);
      return;
   }
   const VkRenderingAttachmentInfo color = GetAttachment(scene.target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ATTACHMENT_LOAD_OP_LOAD);
   const VkRenderingAttachmentInfo depth_stencil = GetAttachment(scene.depth, DEPTH_LAYOUT, VK_ATTACHMENT_LOAD_OP_LOAD);
   const VkRenderingInfo rendering = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = AREA,
      .layerCount = 1,
      .colorAttachmentCount = 1,
      .pColorAttachments = &color,
      .pDepthAttachment = &depth_stencil,
      .pStencilAttachment = &depth_stencil};
   vkCmdBeginRendering(commands, &rendering);
}

void EndPass(VkCommandBuffer commands, bool dynamic)
{
   dynamic ? vkCmdEndRendering(commands) : vkCmdEndRenderPass(commands);
}

struct FrameOptions
{
   bool dynamic = false;
   bool copied = false; // The depth
   bool resolves = false;
   bool reenters = false; // The pass, before its draws
};

void RecordScene(VkCommandBuffer commands, const Scene& scene, const FrameOptions& options)
{
   const bool dynamic = options.dynamic;
   for (const Target* const target : {&scene.target, &scene.output, &scene.resolved})
      Clear(commands, *target, CLEARED);
   options.copied ? CopyDepth(commands, scene) : DrawDepth(commands, scene);

   BeginPass(commands, scene, dynamic);
   if (options.reenters)
   {
      EndPass(commands, dynamic);
      constexpr VkMemoryBarrier ALL = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &ALL, 0, nullptr, 0, nullptr);
      BeginPass(commands, scene, dynamic);
   }
   vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, scene.draws[dynamic]);
   vkCmdSetStencilReference(commands, VK_STENCIL_FACE_FRONT_AND_BACK, STENCIL);
   if (dynamic)
   {
      vkCmdSetDepthTestEnable(commands, VK_TRUE);
      vkCmdSetDepthWriteEnable(commands, VK_TRUE);
      vkCmdSetDepthCompareOp(commands, VK_COMPARE_OP_LESS);
   }
   for (const auto& [push, first_row] : DRAWS)
   {
      SetRects(commands, first_row);
      vkCmdPushConstants(commands, scene.layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(push), &push);
      vkCmdDraw(commands, 3, 1, 0, 0);
   }
   EndPass(commands, dynamic);

   if (options.resolves)
   {
      constexpr VkImageSubresourceLayers LAYERS = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
      constexpr VkImageResolve REGION = {.srcSubresource = LAYERS, .dstSubresource = LAYERS, .extent = {SIZE, SIZE, 1}};
      vkCmdResolveImage(commands, scene.samples.image.image, scene.samples.image.layout, scene.resolved.image.image, scene.resolved.image.layout, 1, &REGION);
   }
   for (const auto& [target, offset] : {std::pair(&scene.target, VkDeviceSize(0)), std::pair(&scene.output, OUTPUT_AT), std::pair(&scene.resolved, RESOLVED_AT)})
   {
      Transition(commands, target->image.image, target->image.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      CopyToBuffer(commands, target->image.image, SIZE, SIZE, scene.readback, offset);
   }
   const VkImage depth = scene.depth.image.image;
   Transition(commands, depth, DEPTH_LAYOUT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, DEPTH_ASPECTS);
   for (const auto& [aspect, offset] : {std::pair(VK_IMAGE_ASPECT_DEPTH_BIT, DEPTH_AT), std::pair(VK_IMAGE_ASPECT_STENCIL_BIT, STENCIL_AT)})
   {
      const VkBufferImageCopy copy = {.bufferOffset = offset, .imageSubresource = {VkImageAspectFlags(aspect), 0, 0, 1}, .imageExtent = {SIZE, SIZE, 1}};
      vkCmdCopyImageToBuffer(commands, depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scene.readback.buffer, 1, &copy);
   }
   constexpr VkMemoryBarrier HOST = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &HOST, 0, nullptr, 0, nullptr);
}

// ---- The comparison ----

// The rows, and an x for each pixel of them that is wrong
std::string GetMap(const std::array<bool, SIZE * SIZE>& wrong)
{
   std::string map;
   for (uint32_t row = 0, first = 0; row < SIZE; row++)
   {
      const auto pixels = wrong.begin() + row * SIZE;
      if (row + 1 < SIZE && std::equal(pixels, pixels + SIZE, pixels + SIZE))
         continue;
      map += (first ? ", " : " [rows ") + std::to_string(first) + "-" + std::to_string(row) + " ";
      std::transform(pixels, pixels + SIZE, std::back_inserter(map), [](bool is_wrong) { return is_wrong ? 'x' : '.'; });
      first = row + 1;
   }
   return map + "]";
}

std::string ToText(const Color& color)
{
   std::string text = "(";
   for (const float channel : color)
      text += (text.size() > 1 ? ", " : "") + std::to_string(channel);
   return text + ")";
}

// For each image its first wrong pixel and a map of them all, and the first wrong bytes of the buffer. Empty when all is right.
std::string Compare(const Scene& scene, const Frame& wanted)
{
   std::string problems;
   const auto is_same = [](float found, float expected) { return std::abs(found - expected) <= TOLERANCE * std::max(std::abs(expected), 1.f); };
   const auto compare = [&](const char* name, const auto& find_problem) {
      std::array<bool, SIZE * SIZE> wrong = {};
      std::string first;
      for (size_t i = 0; i < wrong.size(); i++)
      {
         const std::string problem = find_problem(i);
         wrong[i] = !problem.empty();
         if (wrong[i] && first.empty())
            first = std::string(problems.empty() ? "" : "; ") + name + " at " + std::to_string(i % SIZE) + ", " + std::to_string(i / SIZE) + ": " + problem;
      }
      if (!first.empty())
         problems += first + GetMap(wrong);
   };
   for (const auto& [name, image, offset] : {std::tuple("the target", &wanted.target, VkDeviceSize(0)), std::tuple("the output", &wanted.output, OUTPUT_AT), std::tuple("the resolved image", &wanted.resolved, RESOLVED_AT)})
   {
      const auto* texels = reinterpret_cast<const uint16_t*>(scene.readback.data + offset);
      compare(name, [&](size_t i) {
         Color found;
         std::transform(texels + i * 4, texels + i * 4 + 4, found.begin(), [](uint16_t half) { return XMConvertHalfToFloat(half); });
         return std::ranges::equal(found, (*image)[i], is_same) ? std::string() : ToText(found) + " instead of " + ToText((*image)[i]);
      });
   }
   const auto* depths = reinterpret_cast<const float*>(scene.readback.data + DEPTH_AT);
   compare("the depth", [&](size_t i) { return std::abs(depths[i] - wanted.depth[i]) <= 1e-6f ? std::string() : std::to_string(depths[i]) + " instead of " + std::to_string(wanted.depth[i]); });
   compare("the stencil", [&](size_t i) {
      const uint32_t stencil = uint32_t(scene.readback.data[STENCIL_AT + i]);
      return stencil == STENCIL ? std::string() : std::to_string(stencil);
   });
   for (size_t i = 0; i < DATA_SIZE; i += 4)
   {
      if (i >= WRITTEN_TEXELS.offset && i < WRITTEN_TEXELS.offset + WRITTEN_TEXELS.size)
      {
         float found = 0.f, expected = 0.f;
         memcpy(&found, scene.data.data + i, sizeof(found));
         memcpy(&expected, wanted.data.data() + i, sizeof(expected));
         // What isn't written stays as the bytes it had
         if (is_same(found, expected) || memcmp(&found, &expected, sizeof(found)) == 0)
            continue;
      }
      else if (memcmp(scene.data.data + i, wanted.data.data() + i, 4) == 0)
         continue;
      return problems + (problems.empty() ? "" : "; ") + "the buffer differs at " + std::to_string(i);
   }
   return problems;
}

// What the resolves read, sample by sample: a wrong one isn't theirs
void CheckSamples(const Scene& scene)
{
   for (uint32_t sample = 0; sample < SAMPLES; sample++)
   {
      std::array<bool, SIZE * SIZE> wrong = {};
      std::string first;
      for (uint32_t i = 0; i < SIZE * SIZE; i++)
      {
         SampleTexel found;
         memcpy(&found, scene.samples_readback.data + (sample * SIZE * SIZE + i) * sizeof(found), sizeof(found));
         const SampleTexel expected = {GetSampleColor(i % SIZE, i / SIZE, sample), GetSampleDepth(i % SIZE, i / SIZE, sample)};
         wrong[i] = found.color != expected.color || std::abs(found.depth - expected.depth) > 1e-6f;
         if (wrong[i] && first.empty())
            first = "at " + std::to_string(i % SIZE) + ", " + std::to_string(i / SIZE) + ": " + ToText(found.color) + " and " + std::to_string(found.depth) + " instead of " + ToText(expected.color) +
               " and " + std::to_string(expected.depth);
      }
      Report(first.empty(), "sample " + std::to_string(sample) + " of the images with samples", first.empty() ? first : first + GetMap(wrong));
   }
}
} // namespace

int main(int argc, char** argv)
{
   const bool copied = argc == 4 && std::string_view(argv[3]) == "copied";
   if (argc != 3 && !copied)
      Fail("usage: nvidia|amd <the module's vulkan-1.dll>|plain [copied]", argc);
   const bool plain = std::string_view(argv[2]) == "plain";
   SetEnvironmentVariableA("LUMA_TEST_PASSES", "1"); // The module's events
   // CreateInstance gets the one that is loaded, whichever is next to the app
   const HMODULE luma = plain ? LoadLibraryExW(L"vulkan-1.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : LoadLibraryA(argv[2]);
   const auto is_ready = reinterpret_cast<bool (*)(VkDevice)>(GetProcAddress(luma, "LumaPassesReady"));
   const auto set_case = reinterpret_cast<void (*)(int, const PassResources*)>(GetProcAddress(luma, "LumaPassesSet"));
   const auto get_result = reinterpret_cast<int (*)()>(GetProcAddress(luma, "LumaPassesResult"));
   if (plain ? !luma || is_ready : !is_ready || !set_case || !get_result)
      Fail("the module isn't this test's", GetLastError());

   CreateInstance("Luma passes test", VK_API_VERSION_1_3, &OnMessage);
   if (vulkan != luma)
      Fail("another vulkan-1.dll was loaded", 0);
   FindGpu(argv[1]);
   const uint32_t family = FindGraphicsFamily();
   WindowSwapchain swapchain = {.window = CreateAppWindow(L"Luma Vulkan passes test", 160, 90)};
   swapchain.surface = CreateSurface(swapchain.window, family);
   const VkDeviceQueueCreateInfo queue_info = GetQueueInfo(family);
   constexpr const char* SWAPCHAIN_EXTENSION = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
   // Not what Luma's passes need: it turns that on itself
   constexpr VkPhysicalDeviceFeatures FEATURES = {.sampleRateShading = VK_TRUE};
   const VkPhysicalDeviceVulkan13Features features13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
   CreateDevice({.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &features13,
      .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &queue_info,
      .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = &SWAPCHAIN_EXTENSION,
      .pEnabledFeatures = &FEATURES});
   VK_PASSES_FUNCTIONS(LOAD_DEVICE)
   const VkQueue queue = GetQueue(family);
   const VkCommandBuffer commands = AllocateCommands(CreateCommandPool(family));
   const VkSemaphore acquired = CreateSemaphoreObject();
   const VkFence fence = CreateFence();
   swapchain.Create(160, 90);
   Scene scene = CreateScene();
   const std::vector<std::byte> data = CreateData();
   const PassResources resources = {.output = scene.output.image,
      .source = scene.source.image,
      .exposure = scene.exposure.image,
      .samples = scene.samples.image,
      .sample_depths = scene.sample_depths.image,
      .data = scene.data.buffer,
      .unusable = scene.unusable.buffer};
   const auto draw_frame = [&](PassCase pass, bool dynamic, bool reenters = false) {
      PumpMessages();
      if (!plain)
         set_case(int(pass), &resources);
      memcpy(scene.data.data, data.data(), data.size());
      const uint32_t index = swapchain.Acquire(acquired);
      Begin(commands);
      if (!scene.filled)
         Fill(commands, scene);
      scene.filled = true;
      RecordScene(commands, scene, {.dynamic = dynamic, .copied = copied, .resolves = pass == PassCase::Copy || pass == PassCase::CopyOff, .reenters = reenters});
      ClearForPresent(commands, swapchain.images[index]);
      End(commands);
      Submit(queue, commands, acquired, swapchain.rendered[index], fence);
      WaitAndReset(fence);
      Present(queue, swapchain.handle, index, swapchain.rendered[index]);
   };

   WatchStdin();
   int frames = 1;
   draw_frame(PassCase::Off, false);
   for (const uint64_t start = GetTickCount64(); !plain && !is_ready(device) && GetTickCount64() - start < 30000; frames++)
      draw_frame(PassCase::Off, false);
   if (!plain && !is_ready(device))
      Fail("the module's shaders", 0);
   printf("  %s, the depth is %s, %d frames before the cases\n", plain ? "without Luma" : "with Luma", copied ? "copied" : "drawn", frames);
   CheckSamples(scene);
   for (const bool dynamic : {false, true})
   {
      for (int i = 0; i < int(PassCase::Count); i++)
      {
         const PassCase pass = PassCase(i);
         if (plain)
         {
            // The same frames, with what the app has of them
            const bool is_games = pass == PassCase::Off || pass == PassCase::Copy || pass == PassCase::CopyOff;
            draw_frame(pass, dynamic, !is_games);
            const std::string problem = Compare(scene, GetWanted(pass == PassCase::Copy ? PassCase::CopyOff : (is_games ? pass : PassCase::Off), data));
            Report(problem.empty(), std::string(dynamic ? "dynamic rendering, " : "a render pass, ") + (is_games ? "" : "entered again in place of ") + PASS_NAMES[i], problem);
            continue;
         }
         draw_frame(pass, dynamic);
         const int result = get_result(), expected = pass == PassCase::Off || pass == PassCase::CopyOff ? -1 : 1;
         const std::string problem = result == expected ? Compare(scene, GetWanted(pass, data)) : "the module returned " + std::to_string(result);
         Report(problem.empty(), std::string(dynamic ? "dynamic rendering, " : "a render pass, ") + PASS_NAMES[i], problem);
      }
   }
   printf("ready, %d failures\n", failures);
   fflush(stdout);
   while (!quit)
      draw_frame(PassCase::Last, false);
   DestroyDevice(swapchain.handle);
   EndApp();
}
