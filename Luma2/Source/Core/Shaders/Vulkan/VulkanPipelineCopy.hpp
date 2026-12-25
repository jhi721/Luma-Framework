#pragma once

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
using Utils::Vulkan::Arena;

constexpr VkGraphicsPipelineLibraryFlagsEXT ALL_SUBSETS = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
   VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT | VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;

// A game pipeline's create info, Luma's own. Its handles are the game's: the caller keeps them alive.
struct PipelineCopy
{
   Arena arena;
   bool compute = false;
   // The one that isn't `compute` is unused
   VkGraphicsPipelineCreateInfo graphics = {}; // Without the pointers and handles of the subsets it hasn't
   VkGraphicsPipelineLibraryFlagsEXT subsets = ALL_SUBSETS; // Of a pipeline library, and what one linked from them adds
   std::vector<std::shared_ptr<const PipelineCopy>> parts; // Of a merged one, which points into them
   // The dynamic rendering formats, out of `graphics`' chain: some pipelines are made with others
   std::optional<VkPipelineRenderingCreateInfo> rendering;
   VkComputePipelineCreateInfo compute_info = {};
   std::vector<VkPipelineShaderStageCreateInfo> stages;
   // How it reads its descriptors, sets without either
   bool uses_descriptor_buffers = false;
   bool uses_descriptor_heaps = false;
   std::string left_out; // A structure Luma doesn't know: what's made from the copy may differ from the game's. Empty without.
};

// Puts another shader into a copy's stage, with more bindings for its descriptor heaps. False if the game has some of them.
// `is_patch`: with the game's entry point instead of an HLSL file's.
bool SetModule(VkPipelineShaderStageCreateInfo& stage, VkShaderModule module, bool is_patch, std::span<const VkDescriptorSetAndBindingMappingEXT> added, Arena& arena);

// Where the push data a stage reads ends, with descriptor heaps: its mappings' and its code's
uint32_t GetPushDataEnd(const VkPipelineShaderStageCreateInfo& stage, uint32_t code_end);
// The code's own: a push constant block, and what a mapping puts there of a constant buffer isn't in it
uint32_t GetPushDataEnd(const Spirv::Module& code);

bool IsLibrary(const VkGraphicsPipelineCreateInfo& info);
// Those it's linked from
std::span<const VkPipeline> GetLibraries(const VkGraphicsPipelineCreateInfo& info);

// What the driver reads of a graphics pipeline's state, by what isn't in its create info. Vulkan let the game's other pointers be garbage until 2023.
struct UsedState
{
   // Whether its subpass has any, of a render pass
   bool depth_stencil = true;
   bool colors = true;
   bool advanced_blending = true; // The device has VK_EXT_blend_operation_advanced
};

// The error says why it can't be made again
std::expected<std::unique_ptr<PipelineCopy>, std::string> CopyPipeline(const VkGraphicsPipelineCreateInfo& info, UsedState used);
std::expected<std::unique_ptr<PipelineCopy>, std::string> CopyPipeline(const VkComputePipelineCreateInfo& info);
// Puts the code that `find` knows in place of the identifiers of its shaders: a driver only has to know those of pipelines it has cached. The code
// isn't copied. Empty for one that isn't known.
void AddCode(PipelineCopy& copy, const std::function<std::span<const uint32_t>(std::string_view identifier)>& find);
// The whole pipeline that a linked one stands for: `parts` are its own copy, then its libraries'
std::unique_ptr<PipelineCopy> MergePipeline(std::vector<std::shared_ptr<const PipelineCopy>> parts);
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
