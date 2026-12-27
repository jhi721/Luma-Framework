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
#include "Shaders/ShaderCode.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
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
   Arena code_arena; // The code of `stages`, until StoreCode
   bool compute = false;
   // The one that isn't `compute` is unused
   VkGraphicsPipelineCreateInfo graphics = {}; // Without the pointers and handles of the subsets it hasn't
   VkGraphicsPipelineLibraryFlagsEXT subsets = ALL_SUBSETS; // Of a pipeline library, and what one linked from them adds
   std::vector<std::shared_ptr<const PipelineCopy>> parts; // Of a merged one, which points into them
   // The dynamic rendering formats, out of `graphics`' chain: some pipelines are made with others
   std::optional<VkPipelineRenderingCreateInfo> rendering;
   VkComputePipelineCreateInfo compute_info = {};
   std::vector<VkPipelineShaderStageCreateInfo> stages; // Without the code that `stored_code` has: see LoadedStages
   std::vector<StoredCode> stored_code; // By stage
   // How it reads its descriptors, sets without either
   bool uses_descriptor_buffers = false;
   bool uses_descriptor_heaps = false;
   std::string left_out; // A structure Luma doesn't know: what's made from the copy may differ from the game's. Empty without.
};

// Puts another shader into a copy's stage, with more bindings for its descriptor heaps. False if the game has some of them.
// `is_patch`: with the game's entry point instead of an HLSL file's.
bool SetModule(VkPipelineShaderStageCreateInfo& stage, VkShaderModule module, bool is_patch, std::span<const VkDescriptorSetAndBindingMappingEXT> added, Arena& arena);

// Where the push data a stage reads ends, with descriptor heaps: its mappings' and its code's (Spirv::Module::push_constants_end)
uint32_t GetPushDataEnd(const VkPipelineShaderStageCreateInfo& stage, uint32_t code_end);

using Tracking::Vulkan::IsLibrary;
// Those it's linked from
std::span<const VkPipeline> GetLibraries(const VkGraphicsPipelineCreateInfo& info);

// What the driver reads of a graphics pipeline's state, by what isn't in its create info: the outputs of a render pass' subpass
struct UsedState
{
   Tracking::Vulkan::UsedOutputs outputs;
   bool advanced_blending = true; // The device has VK_EXT_blend_operation_advanced
};

// The error says why it can't be made again
std::expected<std::unique_ptr<PipelineCopy>, std::string> CopyPipeline(const VkGraphicsPipelineCreateInfo& info, UsedState used);
std::expected<std::unique_ptr<PipelineCopy>, std::string> CopyPipeline(const VkComputePipelineCreateInfo& info);
// Puts the code that `find` knows in place of the identifiers of its shaders: a driver only has to know those of pipelines it has cached.
// Empty for one that isn't known.
void AddCode(PipelineCopy& copy, const std::function<StoredCode(std::string_view identifier)>& find);
// Moves the code in the copy's stages to where all the copies share it, once it's patched
void StoreCode(PipelineCopy& copy);

// A copy's stages with their code, for the driver's call
struct LoadedStages
{
   explicit LoadedStages(const PipelineCopy& copy);
   // `stages` points into it
   LoadedStages(const LoadedStages&) = delete;
   LoadedStages& operator=(const LoadedStages&) = delete;

   std::vector<VkPipelineShaderStageCreateInfo> stages;
   std::string error; // Empty if all of the code is there

private:
   std::vector<StoredCode::View> code;
   std::vector<VkShaderModuleCreateInfo> infos;
};

// The whole pipeline that a linked one stands for: `parts` are its own copy, then its libraries'
std::unique_ptr<PipelineCopy> MergePipeline(std::vector<std::shared_ptr<const PipelineCopy>> parts);
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
