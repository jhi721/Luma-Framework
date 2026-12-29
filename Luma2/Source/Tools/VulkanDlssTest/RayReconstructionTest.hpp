#pragma once

#include <cstdint>

#include <vulkan/vulkan_core.h>

// What the app (RayReconstructionTest.cpp) and its game module (Main.cpp) tell each other
namespace Test {
constexpr uint32_t RENDER_WIDTH = 960, RENDER_HEIGHT = 540, OUTPUT_WIDTH = 1920, OUTPUT_HEIGHT = 1080;
// Of the guides' images, which the game renders to a part of
constexpr uint32_t GUIDE_WIDTH = 1024, GUIDE_HEIGHT = 576;
constexpr uint32_t GUIDES = 6;
constexpr uint32_t IDLE_FRAMES = 64; // Until a feature that nothing draws with is released

// What the frame lacks for Ray Reconstruction. The first ones are the guides, in the order of Frame's.
enum class Lack : int
{
   Diffuse,
   Specular,
   Normals,
   HitDistance,
   Opaque, // The color before the transparents, optional as the next one
   Blur, // The depth of field
   Matrices,
   Usage, // A guide that shaders can't read
   FixedResolution,
   Nothing,
};

struct Image
{
   VkImage image = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
   uint32_t width = 0, height = 0;
   VkImageUsageFlags usage = 0;
   VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct Frame
{
   Image color, depth, motion, output;
   Image guides[GUIDES];
   float jitter[2] = {}; // How the samples are moved
   bool reset = false;
   Lack lack = Lack::Nothing;
};

struct State
{
   bool dlss = false; // It's the active provider
   bool active = false; // IsRayReconstructionActive
   bool ran = false; // In the last draw
   uint32_t preset = 0; // NGX's value
   int phases = 0;
   // The features so far, by Luma.log: plain DLSS's, then Ray Reconstruction's
   int made[2] = {}, released[2] = {};
   const char* obstacle = ""; // Until the next call
};
} // namespace Test
