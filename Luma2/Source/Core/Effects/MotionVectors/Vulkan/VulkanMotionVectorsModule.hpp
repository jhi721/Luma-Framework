#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "Common/Math.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

// Core's calls of the Vulkan motion vectors (VulkanMotionVectors.hpp). They do nothing for a game without a config.
namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
struct PipelineCopy;
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders

namespace Tracking {
namespace Vulkan {
struct Call;
struct CommandBuffer;
} // namespace Vulkan
} // namespace Tracking

namespace Effects {
namespace MotionVectors {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

struct State;
struct Layout;

// A game has the module: fixed once its Init ran
bool IsConfigured();
void Reset();

// Once the device has Luma's textures, before its pipelines are followed
void OnCreateDevice(VkDevice device);
// While the device lives, once its command buffers are forgotten
void OnDestroyDevice(const DeviceDispatch& dispatch);

// ---- The game's objects, any thread ----

// A module's code with the position of its vertex shaders invariant, so that they draw to the same depth twice. Empty for `code` as it is: the game's,
// or what Luma made of it.
std::vector<uint32_t> PatchShader(const DeviceDispatch& dispatch, Shaders::Spirv::Code& game_code, std::span<const uint32_t> code);
// The same for the code some pipelines have in place of a module. Empty when there is none.
std::vector<VkGraphicsPipelineCreateInfo> PatchPipelines(State* state, std::span<const VkGraphicsPipelineCreateInfo> infos, Utils::Vulkan::Arena& arena);
// And for a copy to make pipelines from, once its shaders were hashed
void PatchCopy(State* state, Shaders::Variants::Vulkan::PipelineCopy& copy);
// A game's layout with Luma's set after its own. `flags`: of its set layouts. Null without a state.
std::shared_ptr<const Layout> CreateLayout(State* state, const VkPipelineLayoutCreateInfo& info, VkDescriptorSetLayoutCreateFlags flags);
// `copy`: null when there is none, for `error`
void OnCreatePipeline(State* state, VkPipeline pipeline, std::shared_ptr<const Shaders::Variants::Vulkan::PipelineCopy> copy, std::string_view error,
   std::shared_ptr<const Layout> layout, const std::array<uint32_t, Shaders::STAGE_COUNT>& hashes);
// Before the driver can give its handle to another one
void OnDestroyPipeline(const DeviceDispatch& dispatch, VkPipeline pipeline);
void OnSubmit(const DeviceDispatch& dispatch, std::span<const VkCommandBuffer> command_buffers);

// ---- The game's command buffers, on the thread that records them ----

void OnBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCommandBufferUsageFlags usage);
// `sizes` and `strides` can be null
void OnBindVertexBuffers(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, uint32_t first, std::span<const VkBuffer> buffers, const VkDeviceSize* offsets,
   const VkDeviceSize* sizes, const VkDeviceSize* strides);
void OnBindIndexBuffer(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkBuffer buffer, VkDeviceSize offset, std::optional<VkDeviceSize> size, VkIndexType type);
// Once the pass is followed (Tracking::Vulkan), before it begins
void OnBeginPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
// The offset of the current draw's viewport, in pixels
Math::float2 GetJitter(const Tracking::Vulkan::CommandBuffer& command_buffer);
// Right before a draw of the game's
void OnDraw(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, const Tracking::Vulkan::Call& call);
// After the pass ended, its attachments where the game's leaves them and still followed
void OnEndPass(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
} // namespace Vulkan
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
