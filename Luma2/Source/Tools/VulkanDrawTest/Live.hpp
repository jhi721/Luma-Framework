#pragma once

#include <cstdint>

#include <vulkan/vulkan.h>

// What UpgradeTest.cpp and the module say to each other of the upgrades switched while the app runs

enum class LiveRules : uint32_t
{
   None,
   Format, // R8G8B8A8_UNORM's
   OtherFormat, // A2B10G10R10_UNORM_PACK32's
   Size, // 64x36 to 96x54
   FormatAndSize,
   Depth, // D16_UNORM's
   OtherSize, // 64x36 to 128x72
};

struct LiveImage
{
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkExtent2D size = {};
   char reason[200] = {}; // Why it isn't as the rules say
};

struct LiveCounts
{
   uint32_t switched = 0;
   uint32_t behind = 0;
   uint32_t switches = 0;
   uint32_t copies = 0;
   uint64_t bytes = 0;
};
