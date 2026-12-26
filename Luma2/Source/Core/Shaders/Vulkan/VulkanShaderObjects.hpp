#pragma once

#include <cstdint>
#include <memory>
#include <span>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Shaders/Vulkan/VulkanVariants.hpp"

// The shaders the game binds without a pipeline (VK_EXT_shader_object), and the replaced ones in their place. All the graphics shaders bound at once must
// have the same set layouts, and linked ones must all be there: with one replaced, the others can be Luma's copies of the game's.
namespace Luma {
namespace Shaders {
namespace Variants {
namespace Vulkan {
namespace ShaderObjects {
struct DeviceState;

// After the variants', before the game gets the device. Nothing without the extension.
void OnCreateDevice(VkDevice device);
// Before the variants'
void OnDestroyDevice(VkDevice device);

// ---- The game's calls ----

// After it was created. Makes its variant now if there is one.
void OnCreate(const DeviceDispatch& dispatch, VkShaderEXT shader, const VkShaderCreateInfoEXT& info);
// Before
void OnDestroy(const DeviceDispatch& dispatch, VkShaderEXT shader);
// The game's call, with the replaced shaders in their place
void Bind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkShaderStageFlagBits> stages, const VkShaderEXT* shaders);
// A pipeline takes the place of its bind point's shaders
void OnBindPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point);
// At the begin and the end of its recording
void Forget(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);

// ---- The bound ones, on the thread that records the command buffer ----

// Null for the game's
std::shared_ptr<const Built> GetVariant(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point);
// The variant that is published now, or the game's (`original`). Returns GetVariant's.
std::shared_ptr<const Built> Rebind(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point, bool original);
// The same again, after BindGame
void Restore(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point);
// The same after a pass of Luma's, whose pipeline AMD's driver keeps without more
void RestoreOverPipeline(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point);
// The game's for one call, until Restore
void BindGame(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkPipelineBindPoint bind_point);

// ---- Any thread ----

void AddStats(const DeviceDispatch& dispatch, Stats& stats);
// After a publication, on a job. Returns how many shaders failed.
uint32_t Update(DeviceState& state);
} // namespace ShaderObjects
} // namespace Vulkan
} // namespace Variants
} // namespace Shaders
} // namespace Luma
