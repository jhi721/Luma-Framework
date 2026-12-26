#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <vulkan/vulkan_core.h>

// What the report of a lost device says of its queues and of the address of a fault. No Vulkan call, so that it can be checked without a GPU
// (Tools\VulkanDrawTest\LostDeviceTest.cpp): VulkanProgress.hpp keeps the recordings, VulkanValidation.hpp logs.
namespace Luma {
namespace Validation {
namespace Vulkan {
namespace LostDevice {
inline constexpr uint32_t NOT_REACHED = UINT32_MAX;

// How far the GPU got in a recording, which it writes itself
struct Progress
{
   uint32_t done = NOT_REACHED; // Every operation before this one is
   uint32_t begun = NOT_REACHED; // The front end of the GPU got past this many
};

struct Operation
{
   const char* name = ""; // The command's, without "vkCmd"
   const char* stage = nullptr; // Of the shader with `hash`, null when it isn't known
   uint32_t hash = 0;
   bool is_replaced = false; // By a shader of Luma's
   bool is_luma = false; // Not the game's
   bool is_marked = false; // The progress is written ahead of it. Vulkan doesn't allow that everywhere.
   uint32_t pass = 0; // Of Luma's: from 1, in Recording::passes
};

struct Recording
{
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   bool is_luma = false;
   bool is_simultaneous = false; // It may be submitted again while it runs: the progress is of any of these
   std::vector<Operation> operations;
   std::vector<std::string> passes;
   std::map<uint32_t, std::vector<std::shared_ptr<const Recording>>> secondaries; // By the index of their vkCmdExecuteCommands
   uint32_t last_mark = NOT_REACHED; // `done` once all of it is. This while nothing is written: all of it can be where no marker is allowed.
   std::shared_ptr<volatile Progress> progress;
};

struct Queue
{
   VkQueue handle = VK_NULL_HANDLE;
   std::string kind;
   std::deque<std::shared_ptr<const Recording>> submitted; // The oldest first
   uint32_t unfollowed = 0; // Command buffers without a progress
};

// An object's debug name, empty without one
using GetName = std::function<std::string(VkObjectType type, uint64_t handle)>;

bool IsFinished(const Recording& recording);
// It can be submitted again with a progress from the start: the GPU is done with it, as far as that shows when it may run more than once at a time
bool CanRestart(const Recording& recording);
// The recordings that finished, but for the last of them
void RemoveFinished(Queue& queue);
// Lines for the log: where the queue stopped. None for one with nothing submitted.
std::vector<std::string> Describe(const Queue& queue, const GetName& get_name);

// The debug names of the objects, and the addresses the driver binds them to
class Objects
{
public:
   // An empty name takes it away. Only of the types with memory: a game can name any number of others.
   void Name(VkObjectType type, uint64_t handle, std::string name);
   std::string FindName(VkObjectType type, uint64_t handle) const;
   void Bind(VkObjectType type, uint64_t handle, uint64_t address, uint64_t size);
   // An object's name goes with it: its handle can be another's then
   void Unbind(VkObjectType type, uint64_t handle, uint64_t address);
   // Lines for the log: what is, or was until lately, within `precision` (a power of two) of the address
   std::vector<std::string> Describe(uint64_t address, uint64_t precision) const;

private:
   struct Object
   {
      VkObjectType type = VK_OBJECT_TYPE_UNKNOWN;
      uint64_t handle = 0;
      uint64_t address = 0;
      uint64_t size = 0;
      std::string name; // Of a freed one
   };

   std::map<std::pair<VkObjectType, uint64_t>, std::string> names;
   std::unordered_multimap<uint64_t, Object> bound; // By their handles
   std::deque<Object> freed; // The latest first
};
} // namespace LostDevice
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
