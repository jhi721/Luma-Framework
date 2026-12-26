#pragma once

#include <array>
#include <cstdint>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

// Between PassesTest.cpp's app and its module (Passes.cpp): which passes of Luma's run before the first draw of the app's frame
enum class PassCase
{
   Off,
   BuffersDraw,
   BuffersDispatch,
   DepthTest,
   DepthWrite,
   DepthRead, // Tested, and read by the shader
   DepthOnly, // Without a color target
   LumaDepth, // One of Luma's own
   SamplersDraw,
   SamplersDispatch,
   Resolve,
   ResolveExposure,
   ResolveConstants,
   ResolveGamma,
   ResolveFilter,
   ResolveDepthFirst,
   ResolveDepthMin,
   ResolveDepthMax,
   Copy, // In place of the app's vkCmdResolveImage
   CopyOff, // Which runs
   Refused,
   Last, // Several, which the dev tools look at
   Count,
};

constexpr std::array<const char*, size_t(PassCase::Count)> PASS_NAMES = {"no pass", "buffers in a draw", "buffers in a dispatch", "a depth test", "a depth test that writes",
   "a depth test that the shader reads too", "a depth alone", "a depth of Luma's own", "samplers in a draw", "samplers in a dispatch", "a color resolve", "one with an exposure texture",
   "one with an exposure in constants", "one of gamma encoded samples", "one that filters", "a depth resolve, the first sample", "the smallest", "the largest", "in place of the game's resolve",
   "the game's resolve", "refused passes", "several passes"};

constexpr uint32_t PASS_SIZE = 16; // Of all the images
constexpr uint32_t PASS_ROWS = 12; // That the passes draw to with their viewport. The resolves are of the whole.
constexpr uint32_t PASS_ELEMENTS = PASS_SIZE * PASS_ROWS;
constexpr float PASS_DEPTH = 0.5f; // Of what they draw
constexpr std::array<float, 4> PASS_COLOR = {0.5f, 0.25f, 0.125f, 1.f};
constexpr std::array<float, 8> PASS_EXPOSURE = {0.f, 0.f, 0.f, 0.f, 0.25f, 1.f, 2.f, 0.f}; // The resolve's constants: it reads the second one

struct BufferPart
{
   uint32_t offset;
   uint32_t size;
};

// All in one buffer, with something between them that must stay
constexpr BufferPart ITEMS = {256, PASS_ELEMENTS * 32};
constexpr BufferPart RAW = {6656, PASS_ELEMENTS * 4};
constexpr BufferPart TEXELS = {7680, PASS_ELEMENTS * 4};
constexpr BufferPart NUMBERS = {8704, PASS_ELEMENTS * 4};
constexpr BufferPart WRITTEN_ITEMS = {9728, PASS_ELEMENTS * 4};
constexpr BufferPart WRITTEN_RAW = {10752, PASS_ELEMENTS * 4};
constexpr BufferPart WRITTEN_TEXELS = {11776, PASS_ELEMENTS * 16};
constexpr uint32_t DATA_SIZE = 15104;

struct PassImage
{
   VkImage image = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkImageUsageFlags usage = 0;
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED; // At the passes
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   uint32_t size = PASS_SIZE;
};

struct PassResources
{
   PassImage output; // A storage image
   PassImage source; // 4 texels from left to right, for the samplers
   PassImage exposure; // 1x1
   PassImage samples;
   PassImage sample_depths;
   VkBuffer data = VK_NULL_HANDLE;
   VkBuffer unusable = VK_NULL_HANDLE; // Only for copies
};
