#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "Common/Math.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

// Mode::ViewportsOnly on Vulkan: in the activation window, the draws to a target of the target resolution cover all of it. Their viewports and
// scissors are set right before them, and their passes begin with all of the target as their render area.
// The draws to images Upgrade::Vulkan resized get the game's viewports and scissors in the new size the same way.
namespace Luma {
namespace Resources {
namespace Scaling {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

inline constexpr uint32_t MAX_RECTS = 16; // Direct3D's too, and no device has more

// What a draw runs with in place of the game's
struct ScaledRects
{
   std::array<VkViewport, MAX_RECTS> viewports;
   std::array<VkRect2D, MAX_RECTS> scissors;
   uint32_t viewport_count = 0; // 0 when they are the game's
   uint32_t scissor_count = 0;
};

// Draws can run with others than the game's: its options ask for a mode or custom dimensions. Without them only the motion vectors' jitter
// (Effects::MotionVectors::Vulkan) goes through the viewports.
bool ScalesViewports();
// The game's options asked for images of other sizes before its first device: custom dimensions, or Mode::ResourcesAndViewports
bool ResizesImages();
// The game's in the pixels of a resized image
VkRect2D Rescale(const VkRect2D& rect, Math::float2 scale);
VkViewport Rescale(const VkViewport& viewport, Math::float2 scale);
// What the current draw gets, with the window as it is now
ScaledRects GetScaledRects(const DeviceDispatch& dispatch, const Tracking::Vulkan::CommandBuffer& command_buffer);

// The game's graphics pipelines with their fixed viewports and scissors dynamic: they are set before each draw
class PipelineRequest
{
public:
   PipelineRequest(bool followed, uint32_t count, const VkGraphicsPipelineCreateInfo* game);
   PipelineRequest(const PipelineRequest&) = delete;
   PipelineRequest& operator=(const PipelineRequest&) = delete;

   const VkGraphicsPipelineCreateInfo* Get() const { return infos.empty() ? game : infos.data(); }

   bool IsEdited(uint32_t index) const { return !infos.empty() && infos[index].pDynamicState != game[index].pDynamicState; }

   bool IsEdited() const { return !infos.empty(); }

   // The driver refused them
   void Refuse();

private:
   struct Dynamic
   {
      VkPipelineDynamicStateCreateInfo info = {};
      std::vector<VkDynamicState> states;
   };

   const VkGraphicsPipelineCreateInfo* game = nullptr;
   std::vector<VkGraphicsPipelineCreateInfo> infos;
   std::vector<Dynamic> dynamic;
};

// Before the game's pass begins
void GrowRenderArea(const DeviceDispatch& dispatch, VkRenderPassBeginInfo& info);
void GrowRenderArea(const DeviceDispatch& dispatch, VkRenderingInfo& info);

// Around the game's call: the window's shader hashes
void BeforeCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute);
void AfterCall(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, bool compute);
// Right before the draw itself, after Luma's own passes
void BindRects(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);

// What the draw runs with once BindRects did, valid until the next command
struct BoundRects
{
   std::span<const VkViewport> viewports;
   std::span<const VkRect2D> scissors;
};

BoundRects GetBoundRects(const Tracking::Vulkan::CommandBuffer::State& state);
} // namespace Vulkan
} // namespace Scaling
} // namespace Resources
} // namespace Luma
