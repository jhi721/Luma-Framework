// Runs the composite with ray traced reflections of DOOM Eternal on the GPU, NVIDIA's and AMD's one, with its own images and with those of
// Luma_DoomEternal_ReflectionsOcclusion.hlsl. Checks ReflectionsOcclusion.hpp too. Built and run by Check.py. Exit code: the failures.
#define VK_NO_PROTOTYPES
#include <Windows.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "ReflectionsOcclusion.hpp"

namespace {
using DoomEternal::OcclusionSource;
using Luma::Math::float4;
using Luma::Math::uint2;

#define FUNCTIONS(X)                           \
   X(vkGetPhysicalDeviceQueueFamilyProperties) \
   X(vkGetPhysicalDeviceMemoryProperties)      \
   X(vkGetPhysicalDeviceProperties)            \
   X(vkGetPhysicalDeviceFeatures)              \
   X(vkCreateDevice)                           \
   X(vkGetDeviceQueue)                         \
   X(vkCreateBuffer)                           \
   X(vkGetBufferMemoryRequirements)            \
   X(vkCreateImage)                            \
   X(vkGetImageMemoryRequirements)             \
   X(vkAllocateMemory)                         \
   X(vkBindBufferMemory)                       \
   X(vkBindImageMemory)                        \
   X(vkMapMemory)                              \
   X(vkCreateImageView)                        \
   X(vkCreateSampler)                          \
   X(vkCreateShaderModule)                     \
   X(vkCreateDescriptorSetLayout)              \
   X(vkCreatePipelineLayout)                   \
   X(vkCreateComputePipelines)                 \
   X(vkCreateDescriptorPool)                   \
   X(vkResetDescriptorPool)                    \
   X(vkAllocateDescriptorSets)                 \
   X(vkUpdateDescriptorSets)                   \
   X(vkCreateCommandPool)                      \
   X(vkAllocateCommandBuffers)                 \
   X(vkBeginCommandBuffer)                     \
   X(vkEndCommandBuffer)                       \
   X(vkCmdPipelineBarrier)                     \
   X(vkCmdCopyBufferToImage)                   \
   X(vkCmdCopyImageToBuffer)                   \
   X(vkCmdBindPipeline)                        \
   X(vkCmdBindDescriptorSets)                  \
   X(vkCmdDispatch)                            \
   X(vkCmdResetQueryPool)                      \
   X(vkCmdWriteTimestamp)                      \
   X(vkCreateQueryPool)                        \
   X(vkGetQueryPoolResults)                    \
   X(vkQueueSubmit)                            \
   X(vkQueueWaitIdle)                          \
   X(vkDeviceWaitIdle)                         \
   X(vkDestroyDevice)
#define DECLARE(name) PFN_##name name;
FUNCTIONS(DECLARE)
#undef DECLARE
PFN_vkCreateInstance vkCreateInstance;
PFN_vkEnumeratePhysicalDevices vkEnumeratePhysicalDevices;

int failures = 0;

void Check(const std::string& name, bool passed, const std::string& detail = "")
{
   std::printf("%s %s%s%s\n", passed ? "ok  " : "FAIL", name.c_str(), detail.empty() ? "" : ": ", detail.c_str());
   failures += !passed;
}

void Expect(VkResult result, const char* what)
{
   if (result != VK_SUCCESS)
   {
      std::printf("FAIL %s: VkResult %d\n", what, int(result));
      std::fflush(stdout);
      std::exit(100);
   }
}

std::string Format(const char* format, auto... values)
{
   char text[512];
   std::snprintf(text, sizeof(text), format, values...);
   return text;
}

// ---- Numbers ----

uint16_t ToHalf(float value)
{
   const uint32_t bits = std::bit_cast<uint32_t>(value), sign = (bits >> 16) & 0x8000;
   const float magnitude = std::abs(value);
   if (magnitude < 6.103515625e-05f)
      return uint16_t(sign | uint32_t(std::nearbyint(magnitude * 16777216.f)));
   const uint32_t rounded = (bits & 0x7FFFFFFF) + 0xFFF + ((bits >> 13) & 1);
   return uint16_t(sign | std::min(((rounded >> 13) - (112u << 10)), 0x7C00u));
}

float FromHalf(uint16_t half)
{
   const int exponent = (half >> 10) & 31, mantissa = half & 1023;
   const float magnitude = exponent == 0 ? std::ldexp(float(mantissa), -24) : (exponent == 31 ? std::numeric_limits<float>::infinity() : std::ldexp(float(1024 + mantissa), exponent - 25));
   return half & 0x8000 ? -magnitude : magnitude;
}

// Of the game's R11G11B10F: a float of 5 bits of exponent and `bits` of mantissa
uint32_t ToSmallFloat(float value, int bits)
{
   return uint32_t(ToHalf(std::clamp(value, 0.f, 64000.f))) >> (10 - bits);
}

struct Texels
{
   uint2 size;
   std::vector<float4> values;
};

std::vector<std::byte> Encode(const std::vector<float4>& values, VkFormat format)
{
   std::vector<std::byte> bytes;
   const auto add = [&bytes](auto value) {
      const auto* data = reinterpret_cast<const std::byte*>(&value);
      bytes.insert(bytes.end(), data, data + sizeof(value));
   };
   for (const float4& v : values)
   {
      switch (format)
      {
      case VK_FORMAT_R32_SFLOAT: add(v.x); break;
      case VK_FORMAT_R32G32B32A32_SFLOAT: add(v); break;
      case VK_FORMAT_R16G16_SFLOAT: add(std::array{ToHalf(v.x), ToHalf(v.y)}); break;
      case VK_FORMAT_R16G16B16A16_SFLOAT: add(std::array{ToHalf(v.x), ToHalf(v.y), ToHalf(v.z), ToHalf(v.w)}); break;
      case VK_FORMAT_R8G8_UNORM: add(std::array{uint8_t(std::lround(v.x * 255.f)), uint8_t(std::lround(v.y * 255.f))}); break;
      case VK_FORMAT_R8G8B8A8_UNORM: add(std::array{uint8_t(std::lround(v.x * 255.f)), uint8_t(std::lround(v.y * 255.f)), uint8_t(std::lround(v.z * 255.f)), uint8_t(255)}); break;
      case VK_FORMAT_B10G11R11_UFLOAT_PACK32: add(ToSmallFloat(v.x, 6) | (ToSmallFloat(v.y, 6) << 11) | (ToSmallFloat(v.z, 5) << 22)); break;
      default: std::exit(101);
      }
   }
   return bytes;
}

// ---- Vulkan ----

struct Buffer
{
   VkBuffer buffer = VK_NULL_HANDLE;
   VkDeviceSize size = 0;
   std::byte* data = nullptr;
};

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   uint2 size;
};

struct Binding
{
   uint32_t set = 0;
   uint32_t binding = 0;
   VkDescriptorType type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
   VkBuffer buffer = VK_NULL_HANDLE;
   VkImageView view = VK_NULL_HANDLE;
   VkSampler sampler = VK_NULL_HANDLE;
};

struct Pipeline
{
   std::vector<VkDescriptorSetLayout> sets;
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
};

struct Device
{
   VkPhysicalDevice physical = VK_NULL_HANDLE;
   VkDevice device = VK_NULL_HANDLE;
   VkQueue queue = VK_NULL_HANDLE;
   VkCommandBuffer commands = VK_NULL_HANDLE;
   VkDescriptorPool descriptors = VK_NULL_HANDLE;
   VkQueryPool queries = VK_NULL_HANDLE;
   VkPhysicalDeviceMemoryProperties memory = {};
   float period = 0.f;

   VkDeviceMemory Allocate(const VkMemoryRequirements& needs, VkMemoryPropertyFlags flags) const
   {
      uint32_t type = 0;
      while (type < memory.memoryTypeCount && (!(needs.memoryTypeBits & (1u << type)) || (memory.memoryTypes[type].propertyFlags & flags) != flags))
         type++;
      const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = needs.size, .memoryTypeIndex = type};
      VkDeviceMemory result = VK_NULL_HANDLE;
      Expect(vkAllocateMemory(device, &info, nullptr, &result), "vkAllocateMemory");
      return result;
   }

   Buffer MakeBuffer(VkDeviceSize size) const
   {
      const VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
      Buffer result = {.size = size};
      Expect(vkCreateBuffer(device, &info, nullptr, &result.buffer), "vkCreateBuffer");
      VkMemoryRequirements needs;
      vkGetBufferMemoryRequirements(device, result.buffer, &needs);
      const VkDeviceMemory block = Allocate(needs, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      Expect(vkBindBufferMemory(device, result.buffer, block, 0), "vkBindBufferMemory");
      Expect(vkMapMemory(device, block, 0, VK_WHOLE_SIZE, 0, reinterpret_cast<void**>(&result.data)), "vkMapMemory");
      std::memset(result.data, 0, size_t(size));
      return result;
   }

   Buffer MakeBuffer(const auto& values, size_t size) const
   {
      const Buffer result = MakeBuffer(size);
      std::memcpy(result.data, values.data(), std::min(size, values.size() * sizeof(values[0])));
      return result;
   }

   void Begin() const
   {
      const VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      Expect(vkBeginCommandBuffer(commands, &info), "vkBeginCommandBuffer");
   }

   void Submit() const
   {
      Expect(vkEndCommandBuffer(commands), "vkEndCommandBuffer");
      const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &commands};
      Expect(vkQueueSubmit(queue, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit");
      Expect(vkQueueWaitIdle(queue), "vkQueueWaitIdle");
   }

   void Wait() const
   {
      const VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &barrier, 0, nullptr, 0, nullptr);
   }

   // Stays in the general layout. `bytes`: of all layers, empty for one that a shader writes.
   Image MakeImage(uint2 size, VkFormat format, const std::vector<std::byte>& bytes, VkImageViewType type = VK_IMAGE_VIEW_TYPE_2D, uint32_t layers = 1) const
   {
      const bool cube = type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
      VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = cube ? VkImageCreateFlags(VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT) : 0, .imageType = type == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = format, .extent = {size.x, size.y, 1}, .mipLevels = 1, .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT};
      info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | (bytes.empty() ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
      Image result = {.size = size};
      Expect(vkCreateImage(device, &info, nullptr, &result.image), "vkCreateImage");
      VkMemoryRequirements needs;
      vkGetImageMemoryRequirements(device, result.image, &needs);
      Expect(vkBindImageMemory(device, result.image, Allocate(needs, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT), 0), "vkBindImageMemory");
      const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
      Begin();
      const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = result.image, .subresourceRange = range};
      vkCmdPipelineBarrier(commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
      if (!bytes.empty())
      {
         const Buffer staging = MakeBuffer(bytes, bytes.size());
         const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, layers}, .imageExtent = info.extent};
         vkCmdCopyBufferToImage(commands, staging.buffer, result.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
      }
      Wait();
      Submit();
      const VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = result.image, .viewType = type, .format = format, .subresourceRange = range};
      Expect(vkCreateImageView(device, &view, nullptr, &result.view), "vkCreateImageView");
      return result;
   }

   Image MakeImage(const Texels& texels, VkFormat format) const { return MakeImage(texels.size, format, Encode(texels.values, format)); }

   std::vector<std::byte> Read(const Image& image, size_t texel_size) const
   {
      static std::map<size_t, Buffer> buffers;
      const size_t size = size_t(image.size.x) * image.size.y * texel_size;
      Buffer& buffer = buffers[size ^ (size_t(std::bit_cast<uintptr_t>(device)) << 20)];
      if (!buffer.buffer)
         buffer = MakeBuffer(size);
      Begin();
      const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {image.size.x, image.size.y, 1}};
      vkCmdCopyImageToBuffer(commands, image.image, VK_IMAGE_LAYOUT_GENERAL, buffer.buffer, 1, &copy);
      Wait();
      Submit();
      return {buffer.data, buffer.data + size};
   }

   Pipeline MakePipeline(const std::vector<uint32_t>& code, const char* entry, const std::vector<Binding>& bindings) const
   {
      Pipeline result;
      for (uint32_t set = 0; set < 2; set++)
      {
         std::vector<VkDescriptorSetLayoutBinding> slots;
         for (const Binding& binding : bindings)
         {
            if (binding.set == set)
               slots.push_back({.binding = binding.binding, .descriptorType = binding.type, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT});
         }
         const VkDescriptorSetLayoutCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = uint32_t(slots.size()), .pBindings = slots.data()};
         Expect(vkCreateDescriptorSetLayout(device, &info, nullptr, &result.sets.emplace_back()), "vkCreateDescriptorSetLayout");
      }
      const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = uint32_t(result.sets.size()), .pSetLayouts = result.sets.data()};
      Expect(vkCreatePipelineLayout(device, &layout, nullptr, &result.layout), "vkCreatePipelineLayout");
      const VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code.size() * 4, .pCode = code.data()};
      VkShaderModule module = VK_NULL_HANDLE;
      Expect(vkCreateShaderModule(device, &module_info, nullptr, &module), "vkCreateShaderModule");
      const VkComputePipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = entry}, .layout = result.layout};
      Expect(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &result.pipeline), "vkCreateComputePipelines");
      return result;
   }

   void Dispatch(const Pipeline& pipeline, const std::vector<Binding>& bindings, uint2 size) const
   {
      std::array<VkDescriptorSet, 2> sets = {};
      const VkDescriptorSetAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = descriptors, .descriptorSetCount = 2, .pSetLayouts = pipeline.sets.data()};
      Expect(vkAllocateDescriptorSets(device, &info, sets.data()), "vkAllocateDescriptorSets");
      for (const Binding& binding : bindings)
      {
         const VkDescriptorBufferInfo buffer = {.buffer = binding.buffer, .range = VK_WHOLE_SIZE};
         const VkDescriptorImageInfo image = {.sampler = binding.sampler, .imageView = binding.view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
         const VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[binding.set], .dstBinding = binding.binding, .descriptorCount = 1, .descriptorType = binding.type, .pImageInfo = &image, .pBufferInfo = &buffer};
         vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
      }
      vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.pipeline);
      vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline.layout, 0, 2, sets.data(), 0, nullptr);
      vkCmdDispatch(commands, (size.x + 7) / 8, (size.y + 7) / 8, 1);
      Wait();
   }
};

VkSampler MakeSampler(const Device& device, VkFilter filter)
{
   const VkSamplerCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = filter, .minFilter = filter, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   VkSampler sampler = VK_NULL_HANDLE;
   Expect(vkCreateSampler(device.device, &info, nullptr, &sampler), "vkCreateSampler");
   return sampler;
}

std::vector<uint32_t> ReadCode(const char* path)
{
   std::FILE* file = nullptr;
   if (fopen_s(&file, path, "rb") != 0 || !file)
   {
      std::printf("FAIL no file %s\n", path);
      std::exit(102);
   }
   std::vector<uint32_t> code;
   for (uint32_t word; std::fread(&word, 4, 1, file) == 1;)
      code.push_back(word);
   std::fclose(file);
   return code;
}

// The composite writes R11G11B10F, too coarse to compare: RGBA32F instead
std::vector<uint32_t> PatchComposite(const std::vector<uint32_t>& code)
{
   std::vector<uint32_t> result = code;
   int images = 0;
   for (size_t i = 5; i < code.size(); i += code[i] >> 16)
   {
      if ((code[i] & 0xFFFF) == 25 && code[i + 7] == 2) // OpTypeImage, a storage one
      {
         result[i + 8] = 1; // Rgba32f
         images++;
      }
   }
   Check("the composite has storage images to widen", images > 0);
   return result;
}

// ---- The scene ----

constexpr uint32_t PROBES = 64, CUBES = 16;

struct Scene
{
   uint2 size;
   Texels depth, normals, occlusion, mask, reflections;
   std::vector<uint32_t> lists;
   std::vector<float4> cubes; // One color each
   std::vector<float4> parms1, parms2, lights;
};

using Vector = std::array<float, 3>;

Vector DecodeNormal(float x, float y)
{
   Vector n = {x, y, 1.f - std::abs(x) - std::abs(y)};
   if (n[2] < 0.f)
   {
      n[0] = (1.f - std::abs(y)) * (x >= 0.f ? 1.f : -1.f);
      n[1] = (1.f - std::abs(x)) * (y >= 0.f ? 1.f : -1.f);
   }
   const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
   return {n[0] / length, n[1] / length, n[2] / length};
}

Scene MakeScene(uint2 size, uint2 occlusion_size, float brightest)
{
   Scene scene = {.size = size};
   std::mt19937 random(7);
   const auto uniform = [&random](float low, float high) { return low + (high - low) * (float(random() >> 8) / 16777216.f); };
   const size_t count = size_t(size.x) * size.y;
   for (Texels* texels : {&scene.depth, &scene.normals, &scene.mask, &scene.reflections})
      *texels = {.size = size, .values = std::vector<float4>(count)};
   scene.occlusion = {.size = occlusion_size, .values = std::vector<float4>(size_t(occlusion_size.x) * occlusion_size.y)};
   // Flat blocks of 8x8, some along an axis
   constexpr std::array<std::array<float, 2>, 6> AXES = {{{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}}};
   const uint2 blocks = {(size.x + 7) / 8, (size.y + 7) / 8};
   std::vector<std::array<float, 2>> block_normals(size_t(blocks.x) * blocks.y);
   std::vector<float> block_light(block_normals.size());
   for (size_t i = 0; i < block_normals.size(); i++)
   {
      block_normals[i] = i % 4 == 0 ? AXES[i / 4 % AXES.size()] : std::array{FromHalf(ToHalf(uniform(-1, 1))), FromHalf(ToHalf(uniform(-1, 1)))};
      const uint32_t kind = random() % 8;
      block_light[i] = kind == 0 ? 0.f : (kind == 1 ? 1.f : (kind == 2 ? uniform(0, 0.03f) : (kind == 3 ? uniform(0.8f, 1.f) : uniform(0, 1))));
   }
   for (uint32_t y = 0; y < occlusion_size.y; y++)
   {
      for (uint32_t x = 0; x < occlusion_size.x; x++)
      {
         const size_t block = size_t(y * size.y / occlusion_size.y / 8) * blocks.x + x * size.x / occlusion_size.x / 8;
         const Vector normal = DecodeNormal(block_normals[block][0], block_normals[block][1]);
         const float light = block_light[block], noise = light == 1.f ? 0.f : 0.03f;
         const auto encode = [&](float axis) { return std::clamp(axis * light + uniform(-noise, noise), -1.f, 1.f) * 0.5f + 0.5f; };
         scene.occlusion.values[size_t(y) * occlusion_size.x + x] = {encode(normal[0]), encode(normal[1]), encode(normal[2]), 1.f};
      }
   }
   for (size_t i = 0; i < count; i++)
   {
      const size_t block = i / size.x / 8 * blocks.x + i % size.x / 8;
      scene.depth.values[i] = {random() % 16 == 0 ? 0.f : 0.06f, 0, 0, 0}; // Else a view depth of 1
      scene.normals.values[i] = {block_normals[block][0], block_normals[block][1], 0, 0};
      const uint32_t kind = random() % 8;
      const float weight = kind == 0 ? 0.f : (kind == 1 ? 1.f : float(random() % 256) / 255.f);
      const uint32_t type = random() % 6;
      scene.mask.values[i] = {weight, float(type < 4 ? 1u : (type == 4 ? 0u : random() % 4)) / 255.f, 0, 0};
      const float light = random() % 8 == 0 ? 0.f : std::exp2(uniform(-12, std::log2(brightest)));
      scene.reflections.values[i] = {light * uniform(0, 1), light, light * uniform(0, 1), -std::exp2(uniform(-6, 15.9f))};
   }

   // Probes over the picture, whose world positions are its UVs, with 0 to 6 of them in the lists of each 32x32 pixels
   for (uint32_t i = 0; i < CUBES; i++)
      scene.cubes.push_back({uniform(0, 4), uniform(0, 4), uniform(0, 4), 1});
   for (uint32_t i = 0; i < PROBES; i++)
   {
      const float scale_x = 0.5f / uniform(0.3f, 1.5f), scale_y = 0.5f / uniform(0.3f, 1.5f);
      const std::array<float4, 8> probe = {{
         {uniform(0, 1), uniform(0, 1), 0, 0},
         {-1, -1, -1, 0},
         {0, 0, 0, 0.5f},
         {scale_x, 0, 0, 0.5f - uniform(0, 1) * scale_x},
         {0, scale_y, 0, 0.5f - uniform(0, 1) * scale_y},
         {2, 2, 2, i % 2 ? 1.f : uniform(0.1f, 1)}, // w: its strength
         {std::bit_cast<float>(random() % CUBES << 20), 0, 0, 0},
         {uniform(0.2f, 1), uniform(0.2f, 1), uniform(0.2f, 1), uniform(0.5f, 2)},
      }};
      scene.lights.insert(scene.lights.end(), probe.begin(), probe.end());
      scene.parms1.insert(scene.parms1.end(), {probe[0], probe[1], probe[2], probe[6]});
      scene.parms2.insert(scene.parms2.end(), {probe[3], probe[4], probe[5], probe[7]});
   }
   const uint2 tiles = {(size.x + 31) / 32, (size.y + 31) / 32}, coarse = {(size.x + 255) / 256, (size.y + 255) / 256};
   scene.lists.resize((size_t(tiles.x) * tiles.y + size_t(coarse.x) * coarse.y * 24) * 64, 255); // The coarse lists are always longer
   for (size_t tile = 0; tile < size_t(tiles.x) * tiles.y; tile++)
   {
      scene.lists[tile * 64] = uint32_t(tile % 7);
      for (size_t i = 1; i < 7; i++)
         scene.lists[tile * 64 + i] = random() % PROBES;
   }
   return scene;
}

// ---- The composite ----

struct CompositeSettings
{
   bool occlusion = true;
   bool probes = true;
};

class Rig
{
public:
   Rig(const Device& device, const Scene& scene, VkFormat reflections_format, VkFormat mask_format, VkFormat occlusion_format)
       : device(device), size(scene.size), has_alpha(reflections_format == VK_FORMAT_R16G16B16A16_SFLOAT), mask_format(mask_format)
   {
      depth = device.MakeImage(scene.depth, VK_FORMAT_R32_SFLOAT);
      normals = device.MakeImage(scene.normals, VK_FORMAT_R16G16_SFLOAT);
      occlusion = device.MakeImage(scene.occlusion, occlusion_format);
      mask = device.MakeImage(scene.mask, mask_format);
      reflections = device.MakeImage(scene.reflections, reflections_format);
      white = device.MakeImage({.size = {1, 1}, .values = {{1, 1, 1, 0.8f}}}, VK_FORMAT_R32G32B32A32_SFLOAT);
      black = device.MakeImage({.size = {1, 1}, .values = {float4{}}}, VK_FORMAT_R32G32B32A32_SFLOAT);
      whole = device.MakeImage({.size = {1, 1}, .values = {{1, 1.f / 255.f, 0, 0}}}, VK_FORMAT_R32G32B32A32_SFLOAT);
      volume = device.MakeImage({1, 1}, VK_FORMAT_R32G32B32A32_SFLOAT, Encode({float4{}}, VK_FORMAT_R32G32B32A32_SFLOAT), VK_IMAGE_VIEW_TYPE_3D);
      std::vector<float4> faces;
      for (const float4& color : scene.cubes)
         faces.insert(faces.end(), 6, color);
      cubes = device.MakeImage({1, 1}, VK_FORMAT_R32G32B32A32_SFLOAT, Encode(faces, VK_FORMAT_R32G32B32A32_SFLOAT), VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, uint32_t(faces.size()));
      output = device.MakeImage(size, VK_FORMAT_R32G32B32A32_SFLOAT, {});
      second_output = device.MakeImage(size, VK_FORMAT_R32G32B32A32_SFLOAT, {});
      zero_bytes = Encode(std::vector<float4>(size_t(size.x) * size.y), VK_FORMAT_R32G32B32A32_SFLOAT);
      lists = device.MakeBuffer(scene.lists, scene.lists.size() * 4);
      parms1 = device.MakeBuffer(scene.parms1, 65536);
      parms2 = device.MakeBuffer(scene.parms2, 65536);
      lights = device.MakeBuffer(scene.lights, 65536);
      cascades = device.MakeBuffer(65536);
      linear = MakeSampler(device, VK_FILTER_LINEAR);
      point = MakeSampler(device, VK_FILTER_NEAREST);
      const std::array<float, 4> position_to_view = {1, 1, 1.f / float(size.x), 1.f / float(size.y)};
      for (uint32_t i = 0; i < 4; i++)
      {
         view[i] = device.MakeBuffer(1024);
         instance[i] = device.MakeBuffer(256);
         const auto set_view = [&](size_t offset, auto value) { std::memcpy(view[i].data + offset, &value, sizeof(value)); };
         const auto set_instance = [&](size_t offset, auto value) { std::memcpy(instance[i].data + offset, &value, sizeof(value)); };
         const uint32_t tiles_x = (size.x + 31) / 32, tiles_y = (size.y + 31) / 32;
         set_view(0, float4{0, 0, -1.00001f, -0.06f});
         set_view(offsetof(DoomEternal::CompositeView, occlusion_parms), i & 1 ? 1.f : 0.f);
         set_view(80, float4{0, 0, 1, 1}); // clusteredlighting
         set_view(128, float4{160, 90, 64, 0}); // lightscatteringres
         set_view(144, float4{0, 200, 0, 0}); // lightscatteringparms
         set_view(200, std::array<float, 9>{0, 0, 1, 1, 0, 0, 0, 1, 0}); // The frustum: a world position is (uv, 1) * view depth
         set_view(284, std::array<uint32_t, 3>{tiles_x * tiles_y, (size.x + 255) / 256, tiles_x}); // numbintiles, numcoarsebintilesx, numbintilesx
         set_view(324, 1u); // boolean_bits: the deferred composite
         set_instance(offsetof(DoomEternal::CompositeInstance, position_to_view_texture), position_to_view);
         set_instance(16, std::array<float, 4>{float(size.x), float(size.y), position_to_view[2], position_to_view[3]});
         set_instance(52, i & 2 ? 4u : 0u); // boolean_bits: the probes
      }
      for (size_t i = 0; i < outputs.size(); i++)
         outputs[i] = device.MakeImage(size, DoomEternal::GetFormat(DoomEternal::OCCLUSION_OUTPUTS[i], mask_format), {});
      using Type = VkDescriptorType;
      constexpr Type SAMPLED = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, STORAGE = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, SAMPLER = VK_DESCRIPTOR_TYPE_SAMPLER;
      ours = {
         {.binding = 0, .type = SAMPLED, .view = occlusion.view},
         {.binding = 1, .type = SAMPLED, .view = normals.view},
         {.binding = 2, .type = SAMPLED, .view = mask.view},
         {.binding = 3, .type = SAMPLED, .view = reflections.view},
         {.binding = 48, .type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .buffer = instance[0].buffer},
         {.binding = 64, .type = SAMPLER, .sampler = linear},
         {.binding = 65, .type = SAMPLER, .sampler = point},
         {.binding = 96, .type = STORAGE, .view = outputs[0].view},
         {.binding = 97, .type = STORAGE, .view = outputs[1].view},
         {.binding = 98, .type = STORAGE, .view = outputs[2].view},
      };
   }

   // The composite's bindings. With Luma's images where `replaced`.
   std::vector<Binding> GetBindings(bool is_amd, CompositeSettings settings, const Image& reflections_image, const Image& mask_image, bool replaced) const
   {
      const uint32_t constants = (settings.occlusion ? 1 : 0) | (settings.probes ? 2 : 0);
      constexpr VkDescriptorType UNIFORM = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, SSBO = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, STORAGE = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, SAMPLER = VK_DESCRIPTOR_TYPE_SAMPLER;
      std::vector<Binding> result = {
         {.binding = 0, .type = UNIFORM, .buffer = view[constants].buffer},
         {.binding = 1, .type = UNIFORM, .buffer = cascades.buffer},
         {.binding = 2, .view = depth.view},
         {.binding = 3, .type = SAMPLER, .sampler = point},
         {.binding = 4, .type = SAMPLER, .sampler = point},
         {.binding = 5, .view = white.view},
         {.binding = 6, .view = occlusion.view},
         {.binding = 7, .type = SAMPLER, .sampler = linear},
         {.binding = 8, .view = normals.view},
         {.binding = 9, .view = mask_image.view},
         {.binding = 10, .view = reflections_image.view},
         {.binding = 11, .type = SSBO, .buffer = lists.buffer},
         {.set = 1, .binding = 0, .type = UNIFORM, .buffer = instance[constants].buffer},
         {.set = 1, .binding = 1, .type = STORAGE, .view = output.view},
         {.set = 1, .binding = 2, .view = black.view},
         {.set = 1, .binding = 3, .view = black.view},
         {.set = 1, .binding = 4, .type = STORAGE, .view = second_output.view},
      };
      uint32_t next = 12;
      if (is_amd)
      {
         result.push_back({.binding = next++, .type = SSBO, .buffer = lights.buffer});
      }
      else
      {
         result.push_back({.binding = next++, .type = UNIFORM, .buffer = parms1.buffer});
         result.push_back({.binding = next++, .type = UNIFORM, .buffer = parms2.buffer});
      }
      result.push_back({.binding = next++, .view = cubes.view});
      result.push_back({.binding = next++, .type = SAMPLER, .sampler = point});
      result.push_back({.binding = next++, .type = SAMPLER, .sampler = point});
      for (uint32_t i = 0; i < 3; i++)
         result.push_back({.binding = next++, .view = volume.view});
      if (replaced)
      {
         for (size_t i = 0; i < outputs.size(); i++)
         {
            const DoomEternal::CompositeBinding place = DoomEternal::OCCLUSION_SOURCES[size_t(DoomEternal::OCCLUSION_OUTPUTS[i].replaced)];
            std::ranges::find_if(result, [place](const Binding& binding) { return binding.set == place.set && binding.binding == place.binding; })->view = outputs[i].view;
         }
      }
      return result;
   }

   std::vector<Binding> GetOurs(const Image& reflections_image) const
   {
      std::vector<Binding> result = ours;
      result[3].view = reflections_image.view;
      return result;
   }

   // Its picture over a black scene
   std::vector<float4> Run(const Pipeline& pipeline, bool is_amd, CompositeSettings settings, const Image& reflections_image, const Image& mask_image, bool replaced = false) const
   {
      if (!zeros.buffer)
         zeros = device.MakeBuffer(zero_bytes, zero_bytes.size());
      Expect(vkResetDescriptorPool(device.device, device.descriptors, 0), "vkResetDescriptorPool");
      device.Begin();
      const VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {size.x, size.y, 1}};
      vkCmdCopyBufferToImage(device.commands, zeros.buffer, output.image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
      device.Wait();
      device.Dispatch(pipeline, GetBindings(is_amd, settings, reflections_image, mask_image, replaced), size);
      device.Submit();
      return Read<float4>(output);
   }

   void RunOurs(const Pipeline& pipeline, const Image& reflections_image) const
   {
      Expect(vkResetDescriptorPool(device.device, device.descriptors, 0), "vkResetDescriptorPool");
      device.Begin();
      device.Dispatch(pipeline, GetOurs(reflections_image), size);
      device.Submit();
   }

   std::vector<std::array<float, 2>> ReadMask() const
   {
      std::vector<std::array<float, 2>> result;
      if (mask_format == VK_FORMAT_R8G8_UNORM)
      {
         for (const auto& [weight, type] : Read<std::array<uint8_t, 2>>(outputs[1]))
            result.push_back({float(weight) / 255.f, float(type) / 255.f});
      }
      else
      {
         for (const auto& [weight, type] : Read<std::array<uint16_t, 2>>(outputs[1]))
            result.push_back({FromHalf(weight), FromHalf(type)});
      }
      return result;
   }

   template <typename Texel>
   std::vector<Texel> Read(const Image& image) const
   {
      const std::vector<std::byte> bytes = device.Read(image, sizeof(Texel));
      std::vector<Texel> texels(bytes.size() / sizeof(Texel));
      std::memcpy(texels.data(), bytes.data(), bytes.size());
      return texels;
   }

   const Device& device;
   uint2 size;
   bool has_alpha;
   VkFormat mask_format;
   Image depth, normals, occlusion, mask, reflections, white, black, whole, volume, cubes, output, second_output;
   std::array<Image, DoomEternal::OCCLUSION_OUTPUTS.size()> outputs;
   std::vector<Binding> ours;

private:
   std::vector<std::byte> zero_bytes;
   mutable Buffer zeros;
   Buffer lists, parms1, parms2, lights, cascades;
   std::array<Buffer, 4> view, instance; // Bit 0: the occlusion, bit 1: the probes
   VkSampler linear = VK_NULL_HANDLE, point = VK_NULL_HANDLE;
};

float GetChannel(const float4& color, int channel)
{
   return channel == 0 ? color.x : (channel == 1 ? color.y : color.z);
}

float GetLargest(const float4& color)
{
   return std::max({color.x, color.y, color.z});
}

// ---- The comparison ----

void Compare(const std::string& name, const Rig& rig, const Scene& scene, const Pipeline& ours, const Pipeline& composite, bool is_amd)
{
   // All from the game's shader: each part alone, then with Luma's images
   const auto factor = rig.Run(composite, is_amd, {.probes = false}, rig.white, rig.whole);
   const auto rays = rig.Run(composite, is_amd, {.occlusion = false, .probes = false}, rig.reflections, rig.mask);
   const auto probes = rig.Run(composite, is_amd, {.occlusion = false}, rig.black, rig.mask);
   const auto dimmed_probes = rig.Run(composite, is_amd, {}, rig.black, rig.mask);
   const auto game = rig.Run(composite, is_amd, {}, rig.reflections, rig.mask);
   rig.RunOurs(ours, rig.reflections);
   const auto result = rig.Run(composite, is_amd, {}, rig.reflections, rig.mask, true);
   const auto our_reflections = rig.Read<std::array<uint16_t, 4>>(rig.outputs[0]);
   const auto our_mask = rig.ReadMask();
   rig.RunOurs(ours, rig.black);
   const auto result_probes = rig.Run(composite, is_amd, {}, rig.black, rig.mask, true);

   size_t opaque = 0, others = 0, dropped = 0, dim = 0, brighter = 0, probe_pixels = 0, alphas = 0, pixels = 0;
   float rays_error = 0, probes_error = 0, dark_error = 0, others_error = 0, drop_error = 0, drop_loss = 0, largest = 0, lowest_kept = 1;
   double mean_probes_error = 0;
   bool finite = true;
   for (size_t i = 0; i < result.size(); i++)
   {
      if (scene.depth.values[i].x == 0.f)
         continue;
      const float4 stored = {FromHalf(our_reflections[i][0]), FromHalf(our_reflections[i][1]), FromHalf(our_reflections[i][2]), FromHalf(our_reflections[i][3])};
      const bool is_opaque = std::lround(scene.mask.values[i].y * 255.f) == 1;
      const float limit = factor[i].x * 65504.f;
      const bool is_dropped = is_opaque && !(GetLargest(rays[i]) < limit);
      // So close to the limit that the two factors' rounding decides: the quotient is as good
      const bool is_either = is_dropped && GetLargest(rays[i]) < limit * 1.0001f;
      opaque += is_opaque;
      others += !is_opaque;
      dropped += is_dropped;
      dim += is_opaque && factor[i].x < 0.5f;
      brighter += GetLargest(result[i]) > GetLargest(game[i]) * 1.1f;
      alphas += stored.w == (rig.has_alpha ? FromHalf(ToHalf(scene.reflections.values[i].w)) : 1.f);
      pixels++;
      largest = std::max(largest, GetLargest(stored));
      if (is_opaque && !is_dropped && GetLargest(rays[i]) > 0)
         lowest_kept = std::min(lowest_kept, factor[i].x);
      for (int channel = 0; channel < 3; channel++)
      {
         const float got = GetChannel(result[i], channel), ray = GetChannel(rays[i], channel), dimmed = GetChannel(dimmed_probes[i], channel);
         finite &= std::isfinite(got);
         if (!is_opaque)
         {
            others_error = std::max(others_error, std::abs(got - GetChannel(game[i], channel)) / std::max(GetChannel(game[i], channel), 1e-6f));
         }
         else if (is_either)
         {
            rays_error = std::max(rays_error, std::abs(got - ray) / GetLargest(rays[i]));
         }
         else if (is_dropped)
         {
            drop_error = std::max(drop_error, std::abs(got - ray) / std::max(ray, 1e-6f));
            drop_loss = std::max(drop_loss, dimmed / std::max(GetLargest(rays[i]), 1e-6f));
         }
         else
         {
            // Of the rays alone: what the probes are with the same images comes off
            const float ours_probes = GetChannel(result_probes[i], channel);
            if (GetLargest(rays[i]) > GetLargest(probes[i]))
               rays_error = std::max(rays_error, std::abs(got - ours_probes - ray) / std::max(GetLargest(rays[i]), 1e-6f));
            if (dimmed > 1e-4f && factor[i].x > 1e-3f)
            {
               const float error = std::abs(ours_probes - dimmed) / dimmed;
               probes_error = std::max(probes_error, error);
               mean_probes_error += error;
               probe_pixels++;
            }
            else
            {
               dark_error = std::max(dark_error, std::abs(ours_probes - dimmed));
            }
         }
      }
   }
   mean_probes_error /= double(std::max<size_t>(probe_pixels, 1));
   Check(name + ", the scene has every case", opaque > 10000 && others > 5000 && dropped > 100 && dim > 5000 && probe_pixels > 5000, Format("%zu opaque, %zu others, %zu where the quotient doesn't fit, %zu below half", opaque, others, dropped, dim));
   Check(name + ", nothing infinite or NaN, and the stored reflections fit", finite && largest <= 65504.f && largest > 60000.f, Format("up to %.0f", double(largest)));
   Check(name + ", the reflections aren't dimmed", rays_error < 1.5e-3f, Format("off by %.2e of themselves, down to a factor of %.1e", double(rays_error), double(lowest_kept)));
   Check(name + ", the probes are as dim as in the game", probes_error < 5e-3f, Format("off by %.2e of themselves, %.1e on average", double(probes_error), mean_probes_error));
   Check(name + ", also the nearly black ones", dark_error < 1e-3f, Format("off by %.2e", double(dark_error)));
   Check(name + ", other pixels are the game's", others_error < 5e-3f, Format("off by %.2e", double(others_error)));
   Check(name + ", where the quotient doesn't fit: the reflection as it is", drop_error < 1e-5f, Format("off by %.2e", double(drop_error)));
   Check(name + ", and the lost probes are nothing next to it", drop_loss < 5e-3f, Format("%.2e of it", double(drop_loss)));
   Check(name + ", the change is there", brighter > opaque / 10, Format("%zu pixels are brighter by a tenth", brighter));
   Check(name + ", the rays' distances stay in alpha", alphas == pixels, Format("in %zu of %zu pixels", alphas, pixels));
   const bool weights = std::ranges::all_of(our_mask, [](const std::array<float, 2>& texel) { const float type = texel[1] * 255.f; return std::abs(type - std::round(type)) < 0.01f && texel[0] <= 1.f; });
   Check(name + ", the mask keeps its types", weights);
}

// ---- ReflectionsOcclusion.hpp ----

void CheckHeader()
{
   using DoomEternal::CanUndoOcclusion;
   using DoomEternal::HasOcclusion;
   Check("C++: only with the game's occlusion", !HasOcclusion({}) && !HasOcclusion({.occlusion_parms = {-1, 0, 0, 0}}) && !HasOcclusion({.occlusion_parms = {std::numeric_limits<float>::quiet_NaN(), 1, 1, 1}}) && HasOcclusion({.occlusion_parms = {0.1f, 0, 0, 0}}));
   constexpr uint2 SIZE = {3840, 2160};
   const auto get_instance = [](uint2 size) { return DoomEternal::CompositeInstance{{1, 1, 1.f / float(size.x), 1.f / float(size.y)}}; };
   bool fits = true;
   for (uint32_t i = 1; i <= 8192; i++)
      fits &= CanUndoOcclusion(get_instance({i, 8193 - i}), {uint2{i, 8193 - i}, {i, 8193 - i}, {i, 8193 - i}, {i, 8193 - i}});
   Check("C++: any size of the scene", fits);
   Check("C++: an occlusion of another size", CanUndoOcclusion(get_instance(SIZE), {uint2{1920, 1080}, SIZE, SIZE, SIZE}));
   bool missing = false, other = false;
   for (size_t i = 0; i < size_t(OcclusionSource::Count); i++)
   {
      std::array<uint2, size_t(OcclusionSource::Count)> sizes = {SIZE, SIZE, SIZE, SIZE};
      sizes[i] = {};
      missing |= CanUndoOcclusion(get_instance(SIZE), sizes);
      sizes[i] = {1920, 2160};
      other |= OcclusionSource(i) != OcclusionSource::Occlusion && CanUndoOcclusion(get_instance(SIZE), sizes);
   }
   Check("C++: not with a missing image", !missing);
   Check("C++: not with another size of the rest", !other);
   Check("C++: not in a part of the images", !CanUndoOcclusion(get_instance({3839, 2160}), {SIZE, SIZE, SIZE, SIZE}) && !CanUndoOcclusion(get_instance({3840, 2161}), {SIZE, SIZE, SIZE, SIZE}));
}

// ---- Time ----

void Measure(const Device& device, const Pipeline& ours, const Pipeline& composite, bool is_amd)
{
   constexpr uint2 SIZE = {3840, 2160};
   const Scene scene = MakeScene(SIZE, SIZE, 1000.f);
   const Rig rig(device, scene, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT);
   std::array<std::vector<double>, 3> times;
   for (int run = 0; run < 40; run++)
   {
      Expect(vkResetDescriptorPool(device.device, device.descriptors, 0), "vkResetDescriptorPool");
      device.Begin();
      vkCmdResetQueryPool(device.commands, device.queries, 0, 4);
      const auto stamp = [&device](uint32_t query) { vkCmdWriteTimestamp(device.commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, device.queries, query); };
      stamp(0);
      device.Dispatch(composite, rig.GetBindings(is_amd, {}, rig.reflections, rig.mask, false), SIZE);
      stamp(1);
      device.Dispatch(ours, rig.GetOurs(rig.reflections), SIZE);
      stamp(2);
      device.Dispatch(composite, rig.GetBindings(is_amd, {}, rig.reflections, rig.mask, true), SIZE);
      stamp(3);
      device.Submit();
      std::array<uint64_t, 4> ticks = {};
      Expect(vkGetQueryPoolResults(device.device, device.queries, 0, 4, sizeof(ticks), ticks.data(), 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT), "vkGetQueryPoolResults");
      for (size_t i = 0; i < times.size(); i++)
         times[i].push_back(double(ticks[i + 1] - ticks[i]) * device.period * 1e-6);
   }
   for (auto& list : times)
      std::ranges::sort(list);
   std::printf("time on %s at 3840x2160, medians of 40: the pass %.3f ms, the composite with the game's images %.3f ms, with Luma's %.3f ms\n", is_amd ? "AMD" : "NVIDIA", times[1][20], times[0][20], times[2][20]);
}

Device MakeDevice(VkPhysicalDevice physical, bool is_amd)
{
   Device result = {.physical = physical};
   VkPhysicalDeviceProperties properties;
   vkGetPhysicalDeviceProperties(physical, &properties);
   result.period = properties.limits.timestampPeriod;
   vkGetPhysicalDeviceMemoryProperties(physical, &result.memory);
   const float priority = 1.f;
   const VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority}; // Family 0 has everything on NVIDIA and AMD
   const VkPhysicalDeviceFeatures features = {.imageCubeArray = VK_TRUE, .shaderStorageImageExtendedFormats = VK_TRUE, .shaderStorageImageReadWithoutFormat = VK_TRUE, .shaderStorageImageWriteWithoutFormat = VK_TRUE};
   const char* const extension = VK_AMD_SHADER_TRINARY_MINMAX_EXTENSION_NAME; // Of AMD's composite
   const VkDeviceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue, .enabledExtensionCount = is_amd ? 1u : 0u, .ppEnabledExtensionNames = &extension, .pEnabledFeatures = &features};
   Expect(vkCreateDevice(physical, &info, nullptr, &result.device), "vkCreateDevice");
   vkGetDeviceQueue(result.device, 0, 0, &result.queue);
   const VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool commands = VK_NULL_HANDLE;
   Expect(vkCreateCommandPool(result.device, &pool, nullptr, &commands), "vkCreateCommandPool");
   const VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commands, .commandBufferCount = 1};
   Expect(vkAllocateCommandBuffers(result.device, &allocate, &result.commands), "vkAllocateCommandBuffers");
   constexpr std::array<VkDescriptorPoolSize, 5> SIZES = {{{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 256}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 64}, {VK_DESCRIPTOR_TYPE_SAMPLER, 64}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 64}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64}}};
   const VkDescriptorPoolCreateInfo descriptors = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 16, .poolSizeCount = uint32_t(SIZES.size()), .pPoolSizes = SIZES.data()};
   Expect(vkCreateDescriptorPool(result.device, &descriptors, nullptr, &result.descriptors), "vkCreateDescriptorPool");
   const VkQueryPoolCreateInfo queries = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 4};
   Expect(vkCreateQueryPool(result.device, &queries, nullptr, &result.queries), "vkCreateQueryPool");
   return result;
}
} // namespace

// <Luma's SPIR-V> <NVIDIA's composite> <AMD's> <"NVIDIA" or "AMD": the GPU> [--time]
int main(int count, char** arguments)
{
   if (count < 5)
      return 103;
   std::setvbuf(stdout, nullptr, _IONBF, 0); // A crash keeps what was printed
   const bool is_amd_gpu = std::string_view(arguments[4]) == "AMD";
   const HMODULE loader = LoadLibraryW(L"vulkan-1.dll");
   if (!loader)
      return 104;
   const auto get = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(loader, "vkGetInstanceProcAddr"));
   vkCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(get(nullptr, "vkCreateInstance"));
   const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
   const VkInstanceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
   VkInstance instance = VK_NULL_HANDLE;
   Expect(vkCreateInstance(&info, nullptr, &instance), "vkCreateInstance");
#define LOAD(name) name = reinterpret_cast<PFN_##name>(get(instance, #name));
   FUNCTIONS(LOAD)
   LOAD(vkEnumeratePhysicalDevices)
#undef LOAD
   std::array<VkPhysicalDevice, 8> physicals = {};
   uint32_t physical_count = uint32_t(physicals.size());
   vkEnumeratePhysicalDevices(instance, &physical_count, physicals.data());
   const auto physical = std::find_if(physicals.begin(), physicals.begin() + physical_count, [is_amd_gpu](VkPhysicalDevice candidate) {
      VkPhysicalDeviceProperties properties;
      vkGetPhysicalDeviceProperties(candidate, &properties);
      return properties.vendorID == (is_amd_gpu ? 0x1002u : 0x10DEu);
   });
   if (physical == physicals.begin() + physical_count)
   {
      std::printf("skip no such GPU\n");
      return 0;
   }
   const Device device = MakeDevice(*physical, is_amd_gpu);

   CheckHeader();
   // Occlusion of the scene's size and of half of it; the game's formats and Luma's, each with an occlusion of 8 bits, which stays where the engine's code is unknown, and of 16
   const Scene small_scene = MakeScene({640, 384}, {320, 192}, 1000.f), wide = MakeScene({3840, 96}, {3840, 96}, 60000.f);
   constexpr VkFormat EIGHT = VK_FORMAT_R8G8B8A8_UNORM, SIXTEEN = VK_FORMAT_R16G16B16A16_SFLOAT;
   const auto make_game = [&](VkFormat occlusion) { return Rig(device, small_scene, VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R8G8_UNORM, occlusion); };
   const auto make_luma = [&](VkFormat occlusion) { return Rig(device, wide, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R16G16_SFLOAT, occlusion); };
   const Rig game = make_game(EIGHT), game_sixteen = make_game(SIXTEEN), luma = make_luma(SIXTEEN), luma_eight = make_luma(EIGHT);
   const Pipeline ours = device.MakePipeline(ReadCode(arguments[1]), "occlusion_cs", game.ours);
   Pipeline first;
   for (const bool is_amd : {false, true})
   {
      if (is_amd && !is_amd_gpu) // NVIDIA's driver doesn't have its extension
         continue;
      const Pipeline composite = device.MakePipeline(PatchComposite(ReadCode(arguments[is_amd ? 3 : 2])), "main", game.GetBindings(is_amd, {}, game.reflections, game.mask, false));
      const std::string name = is_amd ? "0xE222EDBB" : "0xE0BE29F7";
      Compare(name + ", R11G11B10F and RG8, occlusion of half the size", game, small_scene, ours, composite, is_amd);
      Compare(name + ", the same with an occlusion of 16 bits", game_sixteen, small_scene, ours, composite, is_amd);
      Compare(name + ", RGBA16F and RG16F, 3840 wide, occlusion of 16 bits", luma, wide, ours, composite, is_amd);
      Compare(name + ", the same with an occlusion of 8 bits", luma_eight, wide, ours, composite, is_amd);
      if (is_amd == is_amd_gpu)
         first = composite;
   }
   if (count > 5 && std::string_view(arguments[5]) == "--time")
      Measure(device, ours, first, is_amd_gpu);
   std::fflush(stdout);
   return failures;
}
