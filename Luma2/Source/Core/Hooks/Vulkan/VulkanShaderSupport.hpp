#pragma once

#include <bitset>
#include <cstdint>
#include <span>
#include <string>

struct VkDeviceCreateInfo;
struct VkPhysicalDeviceSubgroupProperties;

namespace Luma {
namespace Hooks {
namespace Vulkan {
// What a device takes in the shaders of its pipelines: the features, extensions and version it was created with, and the card's subgroups
struct ShaderSupport
{
   // Of the tables in VulkanShaderSupport.cpp
   std::bitset<64> capabilities;
   std::bitset<8> extensions;
   // What a module doesn't declare
   bool pixel_shader_writes = false; // fragmentStoresAndAtomics
   bool vertex_pipeline_writes = false; // vertexPipelineStoresAndAtomics
   bool image_float_atomics = false;
   bool buffer_float_atomics = false;
   bool shared_float_atomics = false;
   bool subgroup_dynamic_broadcast = false; // subgroupBroadcastDynamicId
   bool subgroup_extended_types = false; // shaderSubgroupExtendedTypes
   bool subgroup_quads_in_all_stages = false;
   uint32_t subgroup_stages = 0; // VkShaderStageFlags
   uint32_t max_render_targets = 0; // maxFragmentOutputAttachments
};

// Of a device made with `info`. `subgroups`: zeros below Vulkan 1.1, or where they can't be read.
ShaderSupport GetShaderSupport(const VkDeviceCreateInfo& info, uint32_t api_version, const VkPhysicalDeviceSubgroupProperties& subgroups, uint32_t max_render_targets);
// Which of the capabilities and extensions, by their names, the device doesn't have, a line each. `declared`: the numbers of all the shader's
// capabilities. What one of them brings along isn't asked for on its own.
std::string FindMissing(const ShaderSupport& support, std::span<const std::string> capabilities, std::span<const std::string> extensions, std::span<const uint32_t> declared);
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
