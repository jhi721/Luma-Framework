#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Utils/Vulkan/VulkanMemory.hpp"

namespace Luma {
namespace Resources {
namespace Vulkan {
// A device's functions for the objects Luma creates on it. Their holders may outlive the device: what they still hold is destroyed with it.
class Owner
{
public:
   using Destroy = std::move_only_function<void(const Owner& owner)>;

   explicit Owner(const Hooks::Vulkan::DeviceDispatch& dispatch)
       : device(dispatch.device), functions(dispatch.functions), creation(dispatch.creation)
   {
      const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
      if (instance && instance->get_physical_device_memory_properties)
         instance->get_physical_device_memory_properties(dispatch.physical_device, &memory_properties);
   }

   uint64_t Add(Destroy destroy)
   {
      std::scoped_lock lock(mutex);
      objects.emplace(++last, std::move(destroy));
      return last;
   }

   void Release(uint64_t id)
   {
      // Held until it's done, so that the device isn't destroyed meanwhile
      std::scoped_lock lock(mutex);
      const auto it = objects.find(id);
      if (it == objects.end())
         return;
      Hooks::Scope::Guard scope;
      it->second(*this);
      objects.erase(it);
   }

   // While the device lives
   void ReleaseAll()
   {
      std::scoped_lock lock(mutex);
      Hooks::Scope::Guard scope;
      for (auto& [id, destroy] : objects)
         destroy(*this);
      objects.clear();
   }

   std::optional<uint32_t> FindMemoryType(uint32_t allowed, std::initializer_list<VkMemoryPropertyFlags> wanted) const
   {
      return Utils::Vulkan::FindMemoryType(memory_properties, allowed, wanted);
   }

   const VkPhysicalDeviceMemoryProperties& GetMemoryProperties() const { return memory_properties; }

   const VkDevice device;
   const Hooks::Vulkan::DeviceFunctions functions;
   const Hooks::Vulkan::DeviceCreation creation;

private:
   VkPhysicalDeviceMemoryProperties memory_properties = {};
   std::mutex mutex; // Innermost: an object may be released under any other lock
   std::unordered_map<uint64_t, Destroy> objects;
   uint64_t last = 0;
};

// One of its objects
class Owned
{
public:
   Owned() = default;

   Owned(std::shared_ptr<Owner> owner, Owner::Destroy destroy)
       : owner(std::move(owner)), id(this->owner->Add(std::move(destroy)))
   {
   }

   // `destroy` is the device's function for the handle
   template <typename Handle>
   Owned(std::shared_ptr<Owner> owner, void (VKAPI_PTR* Hooks::Vulkan::DeviceFunctions::*destroy)(VkDevice, Handle, const VkAllocationCallbacks*), Handle handle)
       : Owned(std::move(owner), [destroy, handle](const Owner& owner) { (owner.functions.*destroy)(owner.device, handle, nullptr); })
   {
   }

   Owned(Owned&& other) noexcept
       : owner(std::move(other.owner)), id(std::exchange(other.id, 0))
   {
   }

   Owned& operator=(Owned&& other) noexcept
   {
      std::swap(owner, other.owner);
      std::swap(id, other.id);
      return *this;
   }

   ~Owned()
   {
      if (owner)
         owner->Release(id);
   }

private:
   std::shared_ptr<Owner> owner;
   uint64_t id = 0;
};
} // namespace Vulkan
} // namespace Resources
} // namespace Luma
