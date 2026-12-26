#include "Validation/Vulkan/VulkanLostDevice.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <iterator>
#include <ranges>
#include <tuple>

namespace Luma {
namespace Validation {
namespace Vulkan {
namespace LostDevice {
namespace {
// As D3D12's report
constexpr uint32_t SHOWN_BEFORE = 3, SHOWN_AFTER = 4;
constexpr size_t MAX_DESCRIBED = 4; // Command buffers of a queue that began and didn't finish
constexpr size_t MAX_OBJECTS = 16; // Of each kind at an address
constexpr size_t MAX_FREED = 4096;

std::string Quote(const std::string& name)
{
   return name.empty() ? std::string() : std::format(" \"{}\"", name);
}

std::string GetTitle(const Recording& recording, const GetName& get_name)
{
   return std::format("command buffer 0x{:X}{} ({})", reinterpret_cast<uintptr_t>(recording.command_buffer),
      Quote(get_name(VK_OBJECT_TYPE_COMMAND_BUFFER, reinterpret_cast<uintptr_t>(recording.command_buffer))), recording.is_luma ? "Luma's" : "the game's");
}

std::string GetTitle(const Recording& recording, uint32_t index)
{
   const Operation& operation = recording.operations[index];
   std::string title = operation.name;
   if (operation.stage)
      title += std::format(" {} 0x{:08X}{}", operation.stage, operation.hash, operation.is_replaced ? " luma" : "");
   if (operation.is_luma)
      title += operation.pass ? std::format(" (Luma's \"{}\")", recording.passes[operation.pass - 1]) : " (Luma's)";
   return title;
}

bool HasBegun(const Recording& recording)
{
   return recording.progress && (recording.progress->done != NOT_REACHED || recording.progress->begun != NOT_REACHED);
}

// The first operation that isn't known to be done
uint32_t FindFirstUndone(const Recording& recording)
{
   const uint32_t count = uint32_t(recording.operations.size());
   const uint32_t marked = recording.progress ? recording.progress->done : NOT_REACHED;
   uint32_t done = marked == NOT_REACHED ? 0 : std::min(marked, count);
   // Nothing is written between secondary command buffers in a render pass, but in them it is
   for (uint32_t i = done; marked != NOT_REACHED && i < count && (i == done || !recording.operations[i].is_marked); i++)
   {
      const auto found = recording.secondaries.find(i);
      if (found == recording.secondaries.end())
         continue;
      if (std::ranges::any_of(found->second, [](const auto& secondary) { return HasBegun(*secondary); }))
         done = i;
      if (!found->second.empty() && std::ranges::all_of(found->second, [](const auto& secondary) { return IsFinished(*secondary); }))
         done = i + 1;
   }
   return done;
}

void DescribeRecording(const Recording& recording, const std::string& title, const GetName& get_name, std::vector<std::string>& lines)
{
   const uint32_t count = uint32_t(recording.operations.size());
   const uint32_t done = FindFirstUndone(recording);
   const uint32_t marked = recording.progress->begun; // The GPU may still write it
   const uint32_t begun = marked == NOT_REACHED ? 0 : std::min(marked, count);
   std::string line = std::format("{}: {} of {} operations done", title, done, count);
   if (begun > done)
      line += std::format(", {} more begun", begun - done);
   if (recording.is_simultaneous)
      line += ", in one of the times it was submitted";
   const uint32_t first = done - std::min(done, SHOWN_BEFORE), last = std::min(count, done + SHOWN_AFTER);
   for (uint32_t i = first; i < last; i++)
      line += std::format("{}{}{}", i == first ? "; around the first not done (>): " : ", ", i == done ? ">" : "", GetTitle(recording, i));
   lines.push_back(std::move(line));
   const auto found = recording.secondaries.find(done);
   if (found == recording.secondaries.end())
      return;
   const auto stopped = std::ranges::find_if(found->second, [](const auto& secondary) { return HasBegun(*secondary) && !IsFinished(*secondary); });
   if (stopped != found->second.end())
      DescribeRecording(**stopped, "   in its secondary " + GetTitle(**stopped, get_name), get_name, lines);
}

// Null for the types without memory of their own, which no line names
const char* GetTypeName(VkObjectType type)
{
   switch (type)
   {
   case VK_OBJECT_TYPE_BUFFER: return "buffer";
   case VK_OBJECT_TYPE_IMAGE: return "image";
   case VK_OBJECT_TYPE_DEVICE_MEMORY: return "memory";
   case VK_OBJECT_TYPE_COMMAND_BUFFER: return "command buffer";
   case VK_OBJECT_TYPE_COMMAND_POOL: return "command pool";
   case VK_OBJECT_TYPE_DESCRIPTOR_POOL: return "descriptor pool";
   case VK_OBJECT_TYPE_DESCRIPTOR_SET: return "descriptor set";
   case VK_OBJECT_TYPE_PIPELINE: return "pipeline";
   case VK_OBJECT_TYPE_SHADER_EXT: return "shader";
   case VK_OBJECT_TYPE_QUERY_POOL: return "query pool";
   case VK_OBJECT_TYPE_SAMPLER: return "sampler";
   case VK_OBJECT_TYPE_QUEUE: return "queue";
   case VK_OBJECT_TYPE_DEVICE: return "device";
   case VK_OBJECT_TYPE_SWAPCHAIN_KHR: return "swapchain";
   case VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR: return "acceleration structure";
   default: return nullptr;
   }
}

// 32 bit apps extend a dispatchable handle to 64 bits with its sign or without
uint64_t GetHandle(VkObjectType type, uint64_t handle)
{
   constexpr std::array DISPATCHABLE = {VK_OBJECT_TYPE_INSTANCE, VK_OBJECT_TYPE_PHYSICAL_DEVICE, VK_OBJECT_TYPE_DEVICE, VK_OBJECT_TYPE_QUEUE, VK_OBJECT_TYPE_COMMAND_BUFFER};
   return std::ranges::contains(DISPATCHABLE, type) ? uintptr_t(handle) : handle;
}
} // namespace

bool IsFinished(const Recording& recording)
{
   return recording.progress && recording.progress->done != NOT_REACHED && recording.progress->done >= recording.last_mark;
}

bool CanRestart(const Recording& recording)
{
   return !recording.is_simultaneous || IsFinished(recording);
}

void RemoveFinished(Queue& queue)
{
   while (queue.submitted.size() > 1 && IsFinished(*queue.submitted[0]) && IsFinished(*queue.submitted[1]))
      queue.submitted.pop_front();
}

std::vector<std::string> Describe(const Queue& queue, const GetName& get_name)
{
   std::vector<std::string> lines;
   if (queue.submitted.empty() && queue.unfollowed == 0)
      return lines;
   const std::string title =
      std::format("queue 0x{:X}{} ({})", reinterpret_cast<uintptr_t>(queue.handle), Quote(get_name(VK_OBJECT_TYPE_QUEUE, reinterpret_cast<uintptr_t>(queue.handle))), queue.kind);
   size_t described = 0, waiting = 0, unfinished = 0;
   const Recording* finished = nullptr; // The last one ahead of the first that didn't
   const auto describe_last = [&] {
      return finished && !finished->operations.empty()
         ? std::format("{} in {}", GetTitle(*finished, uint32_t(finished->operations.size()) - 1), GetTitle(*finished, get_name))
         : std::string("no operation");
   };
   for (const std::shared_ptr<const Recording>& recording : queue.submitted)
   {
      if (IsFinished(*recording))
      {
         if (unfinished == 0)
            finished = recording.get();
         continue;
      }
      unfinished++;
      // The first one tells where the queue stands, whether it began or not
      if (unfinished > 1 && !HasBegun(*recording))
      {
         waiting++;
         continue;
      }
      if (described++ < MAX_DESCRIBED)
         DescribeRecording(*recording, title + ", " + GetTitle(*recording, get_name), get_name, lines);
      if (unfinished == 1 && finished && FindFirstUndone(*recording) == 0)
         lines.push_back(std::format("{}: the last done before that: {}", title, describe_last()));
   }
   if (unfinished == 0 && finished)
      lines.push_back(std::format("{}: every command buffer finished, the last with {}", title, describe_last()));
   if (described > MAX_DESCRIBED)
      lines.push_back(std::format("{}: {} more command buffers began and didn't finish", title, described - MAX_DESCRIBED));
   if (waiting)
      lines.push_back(std::format("{}: {} more command buffers didn't begin", title, waiting));
   if (queue.unfollowed)
      lines.push_back(std::format("{}: {} command buffers couldn't be followed", title, queue.unfollowed));
   return lines;
}

void Objects::Name(VkObjectType type, uint64_t handle, std::string name)
{
   if (name.empty())
      names.erase({type, GetHandle(type, handle)});
   else if (GetTypeName(type)) // The others would only add up: nothing tells when they go
      names.insert_or_assign({type, GetHandle(type, handle)}, std::move(name));
}

std::string Objects::FindName(VkObjectType type, uint64_t handle) const
{
   const auto found = names.find({type, GetHandle(type, handle)});
   return found != names.end() ? found->second : std::string();
}

void Objects::Bind(VkObjectType type, uint64_t handle, uint64_t address, uint64_t size)
{
   // NVIDIA's driver tells of some twice
   const auto [first, last] = bound.equal_range(handle);
   const auto found = std::find_if(first, last, [&](const auto& entry) { return entry.second.type == type && entry.second.address == address; });
   if (found != last)
      found->second.size = size;
   else
      bound.emplace(handle, Object{.type = type, .handle = handle, .address = address, .size = size});
}

void Objects::Unbind(VkObjectType type, uint64_t handle, uint64_t address)
{
   const auto [first, last] = bound.equal_range(handle);
   const auto found = std::find_if(first, last, [&](const auto& entry) { return entry.second.type == type && entry.second.address == address; });
   if (found == last)
      return;
   Object& object = freed.emplace_front(std::move(found->second));
   bound.erase(found);
   object.name = FindName(type, handle);
   // AMD's driver tells of a memory once per image in it, and of all their ends when it's freed
   const auto [others, end] = bound.equal_range(handle);
   if (std::none_of(others, end, [&](const auto& entry) { return entry.second.type == type; }))
      names.erase({type, GetHandle(type, handle)});
   if (freed.size() > MAX_FREED)
      freed.pop_back();
}

std::vector<std::string> Objects::Describe(uint64_t address, uint64_t precision) const
{
   const uint64_t mask = std::max<uint64_t>(precision, 1) - 1;
   const uint64_t first = address & ~mask, last = address | mask;
   const auto is_there = [&](const Object& object) { return object.size > 0 && object.address <= last && object.address + (object.size - 1) >= first; };
   const auto describe = [](const char* what, const Object& object, const std::string& name) {
      const char* const type = GetTypeName(object.type);
      return std::format("{} {} 0x{:X}{}, 0x{:X} bytes at 0x{:X}", what, type ? type : "object", object.handle, Quote(name), object.size, object.address);
   };
   std::vector<const Object*> living;
   for (const Object& object : bound | std::views::values)
   {
      if (is_there(object))
         living.push_back(&object);
   }
   // The memory's own is the largest
   std::ranges::sort(living, {}, [](const Object* object) { return std::tuple(object->size, object->address, object->handle); });
   std::vector<std::string> lines;
   for (const Object* object : living | std::views::take(MAX_OBJECTS))
      lines.push_back(describe("existing", *object, FindName(object->type, object->handle)));
   for (const Object& object : freed | std::views::filter(is_there) | std::views::take(MAX_OBJECTS))
      lines.push_back(describe("recently freed", object, object.name));
   if (lines.empty())
      lines.push_back("no object is there, nor was one lately");
   return lines;
}
} // namespace LostDevice
} // namespace Vulkan
} // namespace Validation
} // namespace Luma
