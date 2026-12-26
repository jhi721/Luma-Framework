#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Luma.hpp"
#include "Resources/Vulkan/VulkanCBufferReadback.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"

// The module's part of ReadbackTest.cpp: the readers a game's mod has
using namespace Luma;
namespace Readback = Resources::CBufferReadback::Vulkan;

namespace {
std::vector<std::shared_ptr<Readback::Copy>> copies;
} // namespace

extern "C" __declspec(dllexport) bool LumaReadbackMapped(VkDevice device, VkBuffer buffer, VkDeviceSize offset, uint32_t* out)
{
   const std::optional<uint32_t> value = Readback::Read<uint32_t>(device, buffer, offset);
   *out = value.value_or(0);
   return value.has_value();
}

extern "C" __declspec(dllexport) bool LumaReadbackBuffer(VkCommandBuffer commands, VkBuffer buffer, VkDeviceSize offset, void* out, size_t size)
{
   return Readback::ReadBytes(commands, buffer, offset, {static_cast<std::byte*>(out), size});
}

extern "C" __declspec(dllexport) bool LumaReadbackBound(VkCommandBuffer commands, uint32_t set, uint32_t binding, VkDeviceSize offset, void* out, size_t size)
{
   return Readback::ReadBytes(commands, ShaderStage::Compute, set, binding, offset, {static_cast<std::byte*>(out), size});
}

extern "C" __declspec(dllexport) bool LumaReadbackNow(VkCommandBuffer commands, uint32_t set, uint32_t binding, VkDeviceSize offset, void* out, size_t size)
{
   return Readback::ReadNow(commands, ShaderStage::Compute, set, binding, offset, {static_cast<std::byte*>(out), size});
}

extern "C" __declspec(dllexport) bool LumaReadbackPushedNow(VkCommandBuffer commands, uint32_t push_offset, VkDeviceSize offset, void* out, size_t size)
{
   return Readback::ReadPushedNow(commands, push_offset, offset, {static_cast<std::byte*>(out), size});
}

// The writes it follows now. False for a module without the option.
extern "C" __declspec(dllexport) bool LumaReadbackUploads(VkDevice device, size_t* writes, size_t* most, uint64_t* overflows)
{
   const auto dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->objects || !dispatch->objects->uploads)
      return false;
   const Tracking::Vulkan::Uploads::Counts counts = dispatch->objects->uploads->GetCounts();
   *writes = counts.writes;
   *most = counts.most_writes;
   *overflows = counts.overflows;
   return true;
}

// The copy's number for LumaReadbackTry, negative for none
extern "C" __declspec(dllexport) int LumaReadbackRecord(VkCommandBuffer commands, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size)
{
   std::shared_ptr<Readback::Copy> copy = Readback::RecordCopy(commands, buffer, offset, size);
   if (!copy)
      return -1;
   copies.push_back(std::move(copy));
   return int(copies.size()) - 1;
}

extern "C" __declspec(dllexport) bool LumaReadbackTry(int copy, void* out, size_t size)
{
   return copy >= 0 && Readback::TryReadCopy(copies[size_t(copy)], {static_cast<std::byte*>(out), size});
}
