#pragma once

#include <algorithm>
#include <memory>
#include <vector>

#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma::Effects::SR::Vulkan {
// What a library made to draw with the settings (a feature, a context). It sets up its images on the GPU in its first draw's command buffer, and
// only knows that it recorded that: after a game that drops the command buffer, the next draws would read memory that nothing wrote. So another
// command buffer only goes on with one whose first was submitted, and gets its own until then. Usually there's one.
template <typename Made>
class FirstUses
{
public:
   // For a draw on the command buffer. Null when it needs a new one: Add, then Use where its setup is recorded.
   std::shared_ptr<Made> Find(VkCommandBuffer command_buffer)
   {
      using State = Tracking::Vulkan::FirstUse::State;
      std::erase_if(items, [](const Item& item) { return item.first_use && item.first_use->state == State::Dropped; });
      const Hooks::Vulkan::DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
      const Tracking::Vulkan::CommandBuffer* const recorded = dispatch ? Tracking::Vulkan::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
      auto found = std::ranges::find_if(items, [&](const Item& item) { return !item.first_use || (recorded && std::ranges::contains(recorded->first_uses, item.first_use)); });
      if (found == items.end())
      {
         // The last one has the newest history. The others stay with the command buffers that use them.
         const auto submitted = std::ranges::find_last(items, State::Submitted, [](const Item& item) { return item.first_use->state.load(); });
         if (submitted.empty())
            return nullptr;
         items = {Item(*submitted.begin())};
         found = items.begin();
      }
      has_history = found->first_use && found->made.get() == last;
      last = found->made.get();
      return found->made;
   }

   void Add(std::shared_ptr<Made> made)
   {
      has_history = false;
      last = made.get();
      items.push_back({.made = std::move(made)});
   }

   // The one that was found or added last
   void Use(VkCommandBuffer command_buffer)
   {
      const auto used = std::ranges::find(items, last, [](const Item& item) -> const void* { return item.made.get(); });
      if (used != items.end() && !used->first_use)
         used->first_use = Tracking::Vulkan::AddFirstUse(command_buffer);
   }

   // Whether the draw before was with the same one: otherwise it has to start over
   bool HasHistory() const { return has_history; }

   bool IsEmpty() const { return items.empty(); }

   void Clear() { items.clear(); }

private:
   struct Item
   {
      std::shared_ptr<Made> made;
      std::shared_ptr<Tracking::Vulkan::FirstUse> first_use; // Null until then
   };

   std::vector<Item> items; // The oldest first
   const void* last = nullptr; // Only compared
   bool has_history = false;
};
} // namespace Luma::Effects::SR::Vulkan
