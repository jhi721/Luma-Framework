#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
struct CommandBuffer;
struct DescriptorSet;
struct Sampler;
struct SetLayout;
struct UpdateTemplate;
} // namespace Vulkan
} // namespace Tracking

// Luma's copies of the game's samplers (SamplerMirrors.hpp), written to its descriptors in place of the game's. A set the GPU may read can't be
// written: one whose samplers changed since (the setting, the bias) is replaced with a copy of it when it's bound.
namespace Resources {
namespace Samplers {
namespace Vulkan {
using Hooks::Vulkan::DeviceDispatch;

void OnCreateDevice(VkDevice device);
// While the device lives, after its command buffers are forgotten
void OnDestroyDevice(const DeviceDispatch& dispatch);

// What the game's samplers are replaced with now. Empty: nothing is.
struct Selection
{
   const DeviceDispatch* dispatch = nullptr;
   bool swapping = false;
   float offset = 0.f;

   mutable bool is_exact = true; // False once a sampler got one of another offset, as there are too many

   // Null for the game's own. The same one each time while `is_exact`.
   std::shared_ptr<const Tracking::Vulkan::Sampler> Choose(const Tracking::Vulkan::Sampler* sampler) const;
   // The handle for the device, the game's own if nothing replaces it. `game` may be destroyed already where the device ignores it.
   VkSampler Choose(VkSampler game) const;

   bool IsSame(const Selection& other) const { return swapping == other.swapping && offset == other.offset; }
};

Selection GetSelection(const DeviceDispatch& dispatch);

// An immutable sampler's, chosen once: the layouts made with the same sampler must stay compatible
std::shared_ptr<const Tracking::Vulkan::Sampler> ChooseImmutable(const DeviceDispatch& dispatch, const Tracking::Vulkan::Sampler& sampler);

// What a game's call gives the device, with Luma's samplers in it. Lives until the call returns.
class Patch
{
public:
   // Leaves the call as it is on a device whose objects aren't followed
   explicit Patch(const DeviceDispatch& dispatch)
       : dispatch(dispatch)
   {
   }

   // What the calls below chose with. Not set while none of them needed it.
   const Selection& GetSelection() const { return selection; }

   std::span<const VkWriteDescriptorSet> GetWrites(std::span<const VkWriteDescriptorSet> writes);
   const void* GetTemplateData(const Tracking::Vulkan::UpdateTemplate& update_template, const void* data);
   // Pinned ones for the immutable samplers. Null for the info as it is.
   const VkDescriptorSetLayoutCreateInfo* GetSetLayout(const VkDescriptorSetLayoutCreateInfo& info);
   std::span<const VkDescriptorSet> GetSets(VkCommandBuffer command_buffer, std::span<const VkDescriptorSet> sets);
   const VkDescriptorGetInfoEXT* GetDescriptor(const VkDescriptorGetInfoEXT& info);
   const VkSamplerCreateInfo* GetSamplers(std::span<const VkSamplerCreateInfo> samplers);
   const VkBindDescriptorSetsInfoKHR* GetSets(VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR& info);
   const VkPushDescriptorSetInfoKHR* GetPush(const VkPushDescriptorSetInfoKHR& info);

   VkPushDescriptorSetWithTemplateInfoKHR template_push = {}; // For the caller's own

private:
   // What replaces the game's
   struct Copies
   {
      std::vector<VkWriteDescriptorSet> writes;
      std::vector<std::unique_ptr<VkDescriptorImageInfo[]>> images;
      std::vector<std::byte> data;
      std::vector<VkDescriptorSet> sets;
      std::vector<VkDescriptorSetLayoutBinding> bindings;
      std::vector<std::vector<VkSampler>> immutables;
      std::vector<VkSamplerCreateInfo> samplers;
      VkSampler sampler = VK_NULL_HANDLE;
      VkDescriptorImageInfo image = {};
      VkDescriptorSetLayoutCreateInfo set_layout = {};
      VkDescriptorGetInfoEXT descriptor = {};
   };

   Copies& GetCopies()
   {
      if (!copies)
         copies.emplace();
      return *copies;
   }

   const Selection& Select();

   const DeviceDispatch& dispatch;
   bool selected = false;
   Selection selection;
   std::optional<Copies> copies; // Most calls stay as they are
   VkBindDescriptorSetsInfoKHR bind = {};
   VkPushDescriptorSetInfoKHR push = {};
};

// For the sets that replace the game's: its layout may be destroyed before they are made. `info` is what the game's was made with.
void AddLayoutCopy(const DeviceDispatch& dispatch, Tracking::Vulkan::SetLayout& layout, const VkDescriptorSetLayoutCreateInfo& info);

struct Stats
{
   uint32_t samplers = 0; // Luma's
   uint32_t sets = 0; // That replace the game's
};

Stats GetStats(const DeviceDispatch& dispatch);
} // namespace Vulkan
} // namespace Samplers
} // namespace Resources
} // namespace Luma
