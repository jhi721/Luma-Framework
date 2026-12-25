#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Trace/DebugDraw.hpp"
#include "Trace/Vulkan/VulkanCapture.hpp"

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Vulkan {
using Trace::Vulkan::CommandBuffer;
using Trace::Vulkan::DeviceDispatch;

struct Frozen;

// What the debug draw's options change of the game's own draw or dispatch, on its command buffer
class CallChanges
{
public:
   // Freeze Inputs: the textures, constant buffers, read only storage buffers and push constants are the ones of the first call with the option.
   // What it writes, texel buffers, input attachments and Luma's own set stay the frame's.
   // Disable Blends: the targets get what the shader writes, where the game's write mask lets it.
   // Returns why an option couldn't be applied, empty if they were.
   std::string Apply(const DeviceDispatch& dispatch, CommandBuffer& recorded, bool compute, const Options& options, uint64_t generation);
   // The game's again, after it
   void Undo(const DeviceDispatch& dispatch, CommandBuffer& recorded);
   // What the call read in place of the game's view
   std::optional<Trace::Vulkan::BoundView> FindFrozen(const Readback::View& view) const;

private:
   std::string Freeze(const DeviceDispatch& dispatch, CommandBuffer& recorded, uint64_t generation);
   std::string DisableBlends(const DeviceDispatch& dispatch, CommandBuffer& recorded);

   bool compute = false;
   std::shared_ptr<const Frozen> frozen; // Whose inputs are bound
   std::vector<uint32_t> spaces; // Bound in place of the game's
   bool pushed = false;
   VkPipeline pipeline = VK_NULL_HANDLE; // To bind again
   bool enables = false; // The dynamic ones, to set again
};

// The frozen inputs are copied on a command buffer: another one can only read them once it was submitted.
void OnExecuteFrozen(const std::shared_ptr<Trace::Vulkan::Recording>& primary, const std::shared_ptr<Trace::Vulkan::Recording>& secondary);
void OnSubmitFrozen(const std::shared_ptr<Trace::Vulkan::Recording>& recording);
} // namespace Vulkan
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
