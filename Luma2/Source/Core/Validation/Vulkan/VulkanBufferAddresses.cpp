#include "Validation/Vulkan/VulkanBufferAddresses.hpp"

#include <algorithm>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "Utils/Vulkan/VulkanChain.hpp"
#include "Validation/Validation.hpp"
#include "Validation/Vulkan/VulkanValidation.hpp"

namespace Luma {
namespace Validation {
namespace Vulkan {
namespace BufferAddresses {
using Hooks::Vulkan::DeviceDispatch;
using Hooks::Vulkan::DeviceFunctions;

namespace {
constexpr uint32_t VENDOR_ID_AMD = 0x1002;

struct Buffer
{
   VkDeviceSize size = 0;
   VkDeviceAddress address = 0; // 0 until it has memory
};

struct DeviceState
{
   DeviceFunctions next;
   std::mutex mutex;
   std::unordered_map<VkBuffer, Buffer> buffers; // Those with an address
};

std::shared_mutex devices_mutex;
std::unordered_map<VkDevice, std::shared_ptr<DeviceState>> devices;

// The functions are only redirected for a device that is there
std::shared_ptr<DeviceState> GetState(VkDevice device)
{
   std::shared_lock lock(devices_mutex);
   return devices.at(device);
}

// False for one that keeps its usage: the structure of Vulkan 1.4 stands for it
bool AddUsage(VkBufferCreateInfo& info)
{
   if (const auto* const usage = Utils::Vulkan::FindInChain<VkBufferUsageFlags2CreateInfoKHR>(info.pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR))
      return (usage->usage & VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT_KHR) != 0;
   info.usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
   return true;
}

void OnPlaced(DeviceState& state, VkDevice device, VkBuffer buffer)
{
   std::scoped_lock lock(state.mutex);
   const auto found = state.buffers.find(buffer);
   if (found == state.buffers.end())
      return;
   const VkBufferDeviceAddressInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer};
   found->second.address = state.next.GetBufferDeviceAddress(device, &info);
   BindBuffer(buffer, found->second.address, found->second.size);
}

VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer)
{
   const std::shared_ptr<DeviceState> state = GetState(device);
   VkBufferCreateInfo used = *info;
   if (!AddUsage(used))
      return state->next.CreateBuffer(device, info, allocator, buffer);
   if (const VkResult result = state->next.CreateBuffer(device, &used, allocator, buffer); result != VK_SUCCESS)
      return used.usage != info->usage ? state->next.CreateBuffer(device, info, allocator, buffer) : result;
   {
      std::scoped_lock lock(state->mutex);
      state->buffers.insert_or_assign(*buffer, Buffer{.size = used.size});
   }
   if (used.flags & VK_BUFFER_CREATE_SPARSE_BINDING_BIT) // Its addresses are there from the start
      OnPlaced(*state, device, *buffer);
   return VK_SUCCESS;
}

void VKAPI_CALL GetDeviceBufferMemoryRequirements(VkDevice device, const VkDeviceBufferMemoryRequirements* info, VkMemoryRequirements2* requirements)
{
   VkBufferCreateInfo used = *info->pCreateInfo;
   AddUsage(used);
   VkDeviceBufferMemoryRequirements changed = *info;
   changed.pCreateInfo = &used;
   GetState(device)->next.GetDeviceBufferMemoryRequirements(device, &changed, requirements);
}

// The memory of a buffer with an address has to be made for it
VkResult VKAPI_CALL AllocateMemory(VkDevice device, const VkMemoryAllocateInfo* info, const VkAllocationCallbacks* allocator, VkDeviceMemory* memory)
{
   const std::shared_ptr<DeviceState> state = GetState(device);
   // One of the game's own is there for this flag, or for several cards, which such a device doesn't have
   if (Utils::Vulkan::FindInChain<VkMemoryAllocateFlagsInfo>(info->pNext, VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO))
      return state->next.AllocateMemory(device, info, allocator, memory);
   const VkMemoryAllocateFlagsInfo flags = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .pNext = info->pNext, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   VkMemoryAllocateInfo used = *info;
   used.pNext = &flags;
   return state->next.AllocateMemory(device, &used, allocator, memory);
}

VkResult VKAPI_CALL BindBufferMemory(VkDevice device, VkBuffer buffer, VkDeviceMemory memory, VkDeviceSize offset)
{
   const std::shared_ptr<DeviceState> state = GetState(device);
   const VkResult result = state->next.BindBufferMemory(device, buffer, memory, offset);
   if (result == VK_SUCCESS)
      OnPlaced(*state, device, buffer);
   return result;
}

VkResult VKAPI_CALL BindBufferMemory2(VkDevice device, uint32_t count, const VkBindBufferMemoryInfo* infos)
{
   const std::shared_ptr<DeviceState> state = GetState(device);
   const VkResult result = state->next.BindBufferMemory2(device, count, infos);
   for (uint32_t i = 0; result == VK_SUCCESS && i < count; i++)
      OnPlaced(*state, device, infos[i].buffer);
   return result;
}

void VKAPI_CALL DestroyBuffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator)
{
   const std::shared_ptr<DeviceState> state = GetState(device);
   // Ahead of the driver's: its handle can be another thread's next buffer after that
   {
      std::scoped_lock lock(state->mutex);
      if (const auto entry = state->buffers.extract(buffer); entry && entry.mapped().address != 0)
         UnbindBuffer(buffer, entry.mapped().address);
   }
   state->next.DestroyBuffer(device, buffer, allocator);
}
} // namespace

bool IsNeeded(VkPhysicalDevice physical_device, const Hooks::Vulkan::InstanceDispatch& instance_dispatch)
{
   VkPhysicalDeviceProperties properties = {};
   if (WantsDred() && instance_dispatch.get_physical_device_properties)
      instance_dispatch.get_physical_device_properties(physical_device, &properties);
   return properties.vendorID == VENDOR_ID_AMD;
}

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = WantsDred() ? Hooks::Vulkan::FindDevice(device) : nullptr;
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = dispatch ? Hooks::Vulkan::FindInstance(dispatch->physical_device) : nullptr;
   if (!instance || !IsNeeded(dispatch->physical_device, *instance) || dispatch->creation.device_group || !dispatch->functions.GetBufferDeviceAddress ||
      !dispatch->creation.Has(Hooks::Vulkan::UpscalerFeature::BufferDeviceAddress) ||
      !std::ranges::contains(dispatch->creation.extensions, std::string_view(VK_EXT_DEVICE_ADDRESS_BINDING_REPORT_EXTENSION_NAME)))
      return;
   const auto state = std::make_shared<DeviceState>();
   DeviceFunctions& functions = dispatch->functions;
   state->next = functions;
   {
      std::unique_lock lock(devices_mutex);
      devices.insert_or_assign(device, state);
   }
   functions.CreateBuffer = &CreateBuffer;
   functions.DestroyBuffer = &DestroyBuffer;
   functions.AllocateMemory = &AllocateMemory;
   functions.BindBufferMemory = &BindBufferMemory;
   if (functions.BindBufferMemory2)
      functions.BindBufferMemory2 = &BindBufferMemory2;
   if (functions.GetDeviceBufferMemoryRequirements)
      functions.GetDeviceBufferMemoryRequirements = &GetDeviceBufferMemoryRequirements;
}

void OnDestroyDevice(VkDevice device)
{
   std::shared_ptr<DeviceState> state;
   {
      std::unique_lock lock(devices_mutex);
      if (auto entry = devices.extract(device))
         state = std::move(entry.mapped());
   }
   if (!state)
      return;
   std::scoped_lock lock(state->mutex);
   for (const auto& [buffer, placed] : state->buffers)
   {
      if (placed.address != 0)
         UnbindBuffer(buffer, placed.address);
   }
}
} // namespace BufferAddresses
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
