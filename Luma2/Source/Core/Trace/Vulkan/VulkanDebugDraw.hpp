#pragma once

#if DEVELOPMENT
#include <memory>
#include <span>

#include "Trace/DebugDraw.hpp"
#include "Trace/Vulkan/VulkanCallChanges.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"
#include "Trace/Vulkan/VulkanReadback.hpp"

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Vulkan {
using Trace::Vulkan::CommandBuffer;
using Trace::Vulkan::DeviceDispatch;
using Trace::Vulkan::Pipeline;

// Of composition's textures: t2 to t8 for floats, one per kind of texture, and t9 to t15 for integers
constexpr uint32_t FIRST_SLOT = 2;
constexpr uint32_t SLOT_COUNT = 14;

// A call of the picked pass, from before the game module's callbacks until after them
struct MatchedCall
{
   PassTarget target;
   Options options;
   uint64_t generation = 0;
   int32_t local_index = 0; // Among the matching ones of its command buffer
   bool compute = false;
   bool picked = false; // The instance to show
   bool ran = false; // Not replaced by the callbacks
   bool captured = false; // The view of a pass of Luma's in its place
   CallChanges changes;
};

// While debug draw is active:

// Before a call and its callbacks. Null for one that isn't of the picked pass.
std::unique_ptr<MatchedCall> BeginCall(CommandBuffer& recorded, const Pipeline& pipeline, bool compute);
// Around the game's own draw: changes it as the options say, then copies the target's view, splitting its pass (VulkanPasses.hpp)
void BeforeOriginal(const DeviceDispatch& dispatch, CommandBuffer& recorded, MatchedCall& call);
void AfterOriginal(const DeviceDispatch& dispatch, CommandBuffer& recorded, MatchedCall& call);
// After the callbacks, back in the game's pass: copies the view of a replaced one
void EndCall(const DeviceDispatch& dispatch, CommandBuffer& recorded, MatchedCall& call);
// After each call: the same for the image that was picked instead of a pass
void CaptureCall(const DeviceDispatch& dispatch, CommandBuffer& recorded, bool compute);
// After each pass of Luma's and each super resolution, outside a render pass: the same for the images it read and wrote
void CaptureLumaPass(const DeviceDispatch& dispatch, CommandBuffer& recorded, std::string_view name, std::span<const Readback::Vulkan::PassView> views);
// After the end of a pass, before OnEndPass: copies the target when it's one of its attachments
void CapturePassEnd(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries);
// Before a submit: finds the copy that is shown, the last one in the order of the submits
void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers);
// After it succeeded, inside its QueueCall: shows it, on another queue than composition's once the GPU has made it. Costs nothing without one.
void OnSubmitted(const DeviceDispatch& dispatch, VkQueue queue);

// Presenting thread, always: writes composition's textures with the copy, and with images of Luma's where there is none (Vulkan has no null
// ones). `kept` lives until the GPU is done with `command_buffer`. False when the images couldn't be made: the set can't be used then.
bool Bind(const DeviceDispatch& dispatch, VkQueue queue, VkCommandBuffer command_buffer, VkDescriptorSet set, std::shared_ptr<const void>& kept, uint32_t& custom_data_2,
   float& custom_data_3);
// While the device lives
void Release(VkDevice device);
} // namespace Vulkan
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
