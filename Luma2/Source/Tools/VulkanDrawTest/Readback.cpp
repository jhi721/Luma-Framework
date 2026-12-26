#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "Constants.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Luma.hpp"
#include "Readback.hpp"
#include "Resources/Vulkan/VulkanCBufferReadback.hpp"
#include "Resources/Vulkan/VulkanResources.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Tracking/Vulkan/VulkanUploads.hpp"

// The module's part of ReadbackTest.cpp: the readers a game's mod has
using namespace Luma;
namespace Readback = Resources::CBufferReadback::Vulkan;

namespace {
std::vector<std::shared_ptr<Readback::Copy>> copies;

std::mutex constants_mutex;
DrawConstants::Result constants;
VkDevice constants_device = VK_NULL_HANDLE;

void CheckRegisters(const Game::Vulkan::Call& call, ShaderStage stage, uint32_t hash, uint32_t draw, std::span<const uint32_t> registers)
{
   std::array<std::array<float, 4>, DrawConstants::PLAIN.size()> values = {};
   if (!Resources::Database::Vulkan::ReadDxvkConstantsNow(call.command_buffer, stage, hash, registers, std::span(values).first(registers.size())))
   {
      constants.failed++;
      return;
   }
   for (size_t i = 0; i < registers.size(); i++)
   {
      const std::array<float, 4> set = DrawConstants::GetValue(DrawConstants::GetSetter(draw, registers[i]), registers[i] + (stage == ShaderStage::Pixel ? DrawConstants::PIXEL : 0));
      if (values[i] == set)
         continue;
      if (constants.wrong++ == 0)
      {
         constants.first_wrong = draw;
         constants.read = values[i];
         constants.set = set;
      }
   }
}

// Dxvk9Test.cpp draws nothing else with shaders of its own. One call can have several of its draws, that nothing was set between (vkCmdDrawMultiEXT).
Game::DrawResult OnConstantsDraw(const Game::Vulkan::Call& call)
{
   const uint32_t vertex = call.hashes[size_t(ShaderStage::Vertex)], pixel = call.hashes[size_t(ShaderStage::Pixel)];
   const Shaders::DxvkBindings::Shader* const shader = vertex ? Shaders::DxvkBindings::Find(vertex) : nullptr;
   if (!shader || !call.draw)
      return Game::DrawResult::None;
   const std::lock_guard lock(constants_mutex);
   static uint32_t frame = 0, next = 0; // The first triangle that can still be of this frame
   for (uint32_t i = 0; i < call.draw->draw_count; i++)
   {
      const uint32_t triangle = call.draw->start_vertex_or_index / 3 + i;
      frame += triangle < next;
      next = triangle + 1;
      const uint32_t draw = frame * DrawConstants::DRAWS + triangle;
      constants.draws++;
      CheckRegisters(call, ShaderStage::Vertex, vertex, draw, DrawConstants::IsSkinned(draw) ? DrawConstants::SKINNED : DrawConstants::PLAIN);
      constexpr uint32_t COLOR[] = {5};
      CheckRegisters(call, ShaderStage::Pixel, pixel, draw, COLOR);
   }
   return Game::DrawResult::None;
}
} // namespace

void InitConstants()
{
   Game::SetEvents(Game::Events{.on_init_device = [](DeviceData& data) { constants_device = std::get<VkDevice>(data.device); }});
   Game::SetEvents(Game::Vulkan::Events{.on_draw_or_dispatch = &OnConstantsDraw});
}

// What the module read of the draws' constants so far
extern "C" __declspec(dllexport) void LumaReadbackConstants(DrawConstants::Result* result)
{
   const std::lock_guard lock(constants_mutex);
   *result = constants;
   strncpy_s(result->error, Shaders::DxvkBindings::GetConstantErrors().last.c_str(), _TRUNCATE);
   if (const auto dispatch = Hooks::Vulkan::FindDevice(constants_device); dispatch && dispatch->objects && dispatch->objects->uploads)
   {
      const Tracking::Vulkan::Uploads::Counts counts = dispatch->objects->uploads->GetCounts();
      result->from_copies = counts.reads[size_t(Tracking::Vulkan::Uploads::Source::Copy)];
      result->from_mapped = counts.reads[size_t(Tracking::Vulkan::Uploads::Source::Mapped)];
   }
}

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
