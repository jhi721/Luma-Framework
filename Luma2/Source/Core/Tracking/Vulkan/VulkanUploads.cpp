#include "Tracking/Vulkan/VulkanUploads.hpp"

#include <algorithm>
#include <atomic>
#include <iterator>
#include <unordered_set>
#include <utility>

#include "Log/Log.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma {
namespace Tracking {
namespace Vulkan {
using Hooks::Vulkan::ToId;

namespace {
constexpr size_t MIN_PRUNE = 4096;
constexpr size_t MAX_WRITES = 1 << 16; // Some 8 MB
constexpr VkDeviceSize MAX_KEPT = 16 << 10; // More than all the constants of a D3D9 shader
constexpr uint64_t PENDING_FRAMES = 8; // More than a game has in flight: a write submitted longer ago is done

void Log(Uploads::Source source)
{
   static std::atomic<bool> logged[3] = {}; // For all devices
   if (logged[size_t(source)].exchange(true))
      return;
   if (source == Uploads::Source::Copy)
      Log::Info("Vulkan: the constants of the game's calls are read from the source of the copies that upload them");
   else if (source == Uploads::Source::Mapped)
      Log::Info("Vulkan: the constants of the game's calls are read from their own buffers, which the CPU has mapped");
   else
      Log::Info("Vulkan: the constants of a call of the game's can't be read in the same frame (no copy in a command buffer that is still recorded, and not mapped)");
}
} // namespace

Uploads::Uploads(std::shared_ptr<MappedMemory> mapped) : mapped(std::move(mapped)), prune_at(MIN_PRUNE)
{
}

void Uploads::Cut(Writes& writes, VkDeviceSize begin, VkDeviceSize end)
{
   auto it = writes.lower_bound(begin);
   if (it != writes.begin() && std::prev(it)->second.end > begin)
      --it;
   while (it != writes.end() && it->first < end)
   {
      const VkDeviceSize start = it->first;
      if (it->second.end > end)
      {
         Write rest = it->second;
         rest.source_offset += end - start;
         writes.emplace(end, std::move(rest));
         count++;
      }
      if (start < begin)
      {
         it->second.end = begin;
         ++it;
         continue;
      }
      it = writes.erase(it);
      count--;
   }
}

void Uploads::Prune()
{
   std::unordered_set<uint64_t> in_use;
   {
      std::shared_lock lock(mapped->mutex);
      for (const auto& [memory, mapping] : mapped->mappings)
         in_use.insert(memory);
   }
   const uint64_t frame = Shaders::GetFrame();
   std::scoped_lock lock(mutex);
   const bool at_limit = count >= MAX_WRITES;
   for (auto memory = memories.begin(); memory != memories.end();)
   {
      // An old one only tells that the CPU's view of the memory may be behind
      const bool is_mapped = in_use.contains(memory->first);
      count -= std::erase_if(memory->second, [&](const auto& write) { return write.second.recording.expired() && ((!is_mapped && !write.second.kept) || frame - write.second.frame >= PENDING_FRAMES); });
      memory = memory->second.empty() ? memories.erase(memory) : std::next(memory);
   }
   if (at_limit && count > MAX_WRITES / 2) // Else the next one would be here again soon
   {
      memories.clear();
      count = 0;
      blind_until = frame + PENDING_FRAMES;
      if (overflows++ == 0)
         Log::Warning("Vulkan: the game records more copies to buffers than Luma follows, its constants aren't read for some frames");
   }
   prune_at = std::clamp(count * 2, MIN_PRUNE, MAX_WRITES);
}

void Uploads::OnWrite(std::shared_ptr<UploadRecording>& recording, const Buffer& target, VkDeviceSize offset, VkDeviceSize size, std::shared_ptr<const Buffer> source, VkDeviceSize source_offset)
{
   if (target.memory == VK_NULL_HANDLE || offset >= target.size)
      return;
   size = std::min(size, target.size - offset);
   if (size == 0)
      return;
   if (!recording || recording->thread != std::this_thread::get_id())
      recording = std::make_shared<UploadRecording>();
   const uint64_t mapping = source ? GetMappingId(*source) : 0;
   if (mapping == 0)
      source.reset();
   const VkDeviceSize begin = target.memory_offset + offset;
   bool prunes = false;
   {
      std::scoped_lock lock(mutex);
      Writes& writes = memories[ToId(target.memory)];
      Cut(writes, begin, begin + size);
      if (source)
         recording->last[recording->copies++ % recording->last.size()] = {ToId(target.memory), begin};
      writes.emplace(begin, Write{begin + size, std::move(source), source_offset, mapping, recording, Shaders::GetFrame()});
      most_writes = std::max(most_writes, ++count);
      prunes = count >= prune_at;
   }
   if (prunes)
      Prune();
}

void Uploads::KeepLast(const UploadRecording& recording)
{
   const auto find = [&](const UploadRecording::Place& place) -> Write* {
      const auto memory = memories.find(place.memory);
      if (memory == memories.end())
         return nullptr;
      const auto it = memory->second.find(place.begin);
      return it != memory->second.end() && it->second.source && it->second.recording.lock().get() == &recording ? &it->second : nullptr;
   };
   for (size_t i = 0; i < std::min(recording.copies, recording.last.size()); i++)
   {
      const UploadRecording::Place& place = recording.last[i];
      Write write;
      {
         std::scoped_lock lock(mutex);
         if (const Write* found = find(place))
            write = *found;
      }
      const VkDeviceSize size = write.source ? write.end - place.begin : 0;
      if (size == 0 || size > MAX_KEPT)
         continue;
      auto kept = std::make_shared<Kept>(Kept{recording.thread, write.source_offset, std::vector<std::byte>(size_t(size))});
      if (!CopyMapped(*write.source, write.source_offset, kept->bytes, write.mapping))
         continue;
      std::scoped_lock lock(mutex);
      if (Write* found = find(place)) // Another one may have cut it: what is left of it is among the bytes
         found->kept = std::move(kept);
   }
}

void Uploads::RemoveBuffer(const Buffer& buffer)
{
   std::scoped_lock lock(mutex);
   if (const auto it = memories.find(ToId(buffer.memory)); it != memories.end())
      Cut(it->second, buffer.memory_offset, buffer.memory_offset + buffer.size);
}

void Uploads::RemoveMemory(VkDeviceMemory memory)
{
   std::scoped_lock lock(mutex);
   if (const auto it = memories.find(ToId(memory)); it != memories.end())
   {
      count -= it->second.size();
      memories.erase(it);
   }
}

void Uploads::OnSubmitAgain()
{
   std::scoped_lock lock(mutex);
   blind_until = Shaders::GetFrame() + PENDING_FRAMES;
}

Uploads::Source Uploads::Read(const Buffer& buffer, VkDeviceSize offset, std::span<std::byte> out)
{
   const auto end_with = [&](Source source) {
      if (reads[size_t(source)].fetch_add(1, std::memory_order_relaxed) == 0)
         Log(source);
      return source;
   };
   if (buffer.memory == VK_NULL_HANDLE || offset > buffer.size || out.size() > buffer.size - offset || buffer.is_removed.load(std::memory_order_acquire))
      return end_with(Source::None);
   const VkDeviceSize begin = buffer.memory_offset + offset, end = begin + out.size();
   // Of the write that covers the range
   std::shared_ptr<const Buffer> source;
   std::shared_ptr<const Kept> kept;
   std::shared_ptr<const UploadRecording> recording; // Its bytes are kept before it goes
   VkDeviceSize source_offset = 0; // Of the range's first byte
   uint64_t mapping = 0;
   bool is_written = false, is_blind = false;
   const uint64_t frame = Shaders::GetFrame();
   {
      std::shared_lock lock(mutex);
      is_written = is_blind = frame < blind_until;
      const auto memory = memories.find(ToId(buffer.memory));
      if (memory != memories.end())
      {
         auto it = memory->second.lower_bound(begin);
         if (it != memory->second.begin() && std::prev(it)->second.end > begin)
            --it;
         if (it != memory->second.end() && it->first <= begin && it->second.end >= end)
         {
            const Write& write = it->second;
            source_offset = write.source_offset + (begin - it->first);
            recording = write.recording.lock();
            if (recording)
            {
               source = write.source;
               mapping = write.mapping;
            }
            else
               kept = write.kept;
         }
         for (; !recording && it != memory->second.end() && it->first < end; ++it)
            is_written = is_written || !it->second.recording.expired() || frame - it->second.frame < PENDING_FRAMES;
      }
   }
   if (recording)
   {
      // Of another thread's command buffer nothing says that it runs before this call
      const bool is_read = source && recording->thread == std::this_thread::get_id() && !source->is_removed.load(std::memory_order_acquire) && CopyMapped(*source, source_offset, out, mapping);
      return end_with(is_read ? Source::Copy : Source::None);
   }
   // The CPU may have written to a mapped one since
   if (kept && kept->thread == std::this_thread::get_id() && !is_blind && !IsMapped(buffer))
   {
      std::ranges::copy(std::span(kept->bytes).subspan(size_t(source_offset - kept->source_offset), out.size()), out.begin());
      return end_with(Source::Copy);
   }
   return end_with(!is_written && CopyMapped(buffer, offset, out) ? Source::Mapped : Source::None);
}

Uploads::Counts Uploads::GetCounts()
{
   std::shared_lock lock(mutex);
   return {.reads = {reads[0], reads[1], reads[2]}, .writes = count, .most_writes = most_writes, .overflows = overflows};
}

void OnResetCommandBuffer(Objects& objects, VkCommandBuffer command_buffer)
{
   if (const std::shared_ptr<CommandBuffer> found = objects.uploads ? objects.command_buffers.Find(command_buffer) : nullptr)
      found->state.uploads.reset();
}

void OnResetCommandPool(Objects& objects, VkCommandPool pool)
{
   if (!objects.uploads)
      return;
   objects.command_buffers.RemoveIf([&](CommandBuffer& command_buffer) {
      if (command_buffer.pool == ToId(pool))
         command_buffer.state.uploads.reset();
      return false;
   });
}
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
