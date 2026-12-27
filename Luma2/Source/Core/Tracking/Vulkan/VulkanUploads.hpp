#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Tracking/Vulkan/VulkanObjects.hpp"

// Where the CPU has what a call of the game's reads from a buffer in video memory: in the source of the copy that uploads it, as long as the command buffer
// with the copy is still recorded. The app can't write over the source before the GPU is done with that command buffer, so it has the call's own bytes.
// Of its last copies Luma keeps the bytes at the submit: DXVK can submit a frame between the upload of a draw's constants and the draw.
// Only for a module with Resources::Bindings::Options::track_uploads.
namespace Luma {
namespace Tracking {
namespace Vulkan {
// Lives as long as what a command buffer recorded can't have run: its owner drops it at the submit, a reset, the next begin and when it's freed
struct UploadRecording
{
   struct Place
   {
      uint64_t memory = 0;
      VkDeviceSize begin = 0;
   };

   const std::thread::id thread = std::this_thread::get_id();
   std::array<Place, 8> last = {}; // Its last copies, under the mutex of Uploads
   size_t copies = 0; // All of them
};

class Uploads
{
public:
   enum class Source : uint8_t
   {
      None, // It isn't certain what the call reads
      Mapped, // The CPU has the buffer itself mapped, and no command wrote to it lately
      Copy,
   };

   struct Counts
   {
      uint64_t reads[3] = {}; // By Source
      size_t writes = 0; // Followed now
      size_t most_writes = 0;
      uint64_t overflows = 0;
   };

   explicit Uploads(std::shared_ptr<MappedMemory> mapped);

   // A command of the game's writes to the range: `source` null for what the CPU can't read back
   void OnWrite(std::shared_ptr<UploadRecording>& recording, const Buffer& target, VkDeviceSize offset, VkDeviceSize size, std::shared_ptr<const Buffer> source = nullptr, VkDeviceSize source_offset = 0);
   void RemoveBuffer(const Buffer& buffer);
   void RemoveMemory(VkDeviceMemory memory);
   // Ahead of the submit: what a call that is recorded after it can still read
   void KeepLast(const UploadRecording& recording);
   // A command buffer that was recorded once runs again: its writes aren't followed any more, so a mapped buffer isn't trusted for some frames
   void OnSubmitAgain();
   // What a call recorded now, on this thread, reads. Nothing is written for None.
   Source Read(const Buffer& buffer, VkDeviceSize offset, std::span<std::byte> out);
   Counts GetCounts();

private:
   // A copy's bytes, once its command buffer is submitted
   struct Kept
   {
      std::thread::id thread;
      VkDeviceSize source_offset = 0; // Of the first one
      std::vector<std::byte> bytes;
   };

   struct Write
   {
      VkDeviceSize end = 0;
      std::shared_ptr<const Buffer> source;
      VkDeviceSize source_offset = 0;
      uint64_t mapping = 0; // Of the source's memory then
      std::weak_ptr<const UploadRecording> recording;
      uint64_t frame = 0;
      std::shared_ptr<const Kept> kept;
   };

   using Writes = std::map<VkDeviceSize, Write>; // By their start in the memory, none over another

   // The parts of the writes in the range go
   void Cut(Writes& writes, VkDeviceSize begin, VkDeviceSize end);
   void Prune();

   const std::shared_ptr<MappedMemory> mapped;
   std::shared_mutex mutex; // Never held with another lock
   std::unordered_map<uint64_t, Writes> memories; // By memory, not by buffer: several buffers can share it
   size_t count = 0;
   size_t prune_at;
   uint64_t blind_until = 0; // Until this frame there may be writes that aren't followed
   size_t most_writes = 0;
   uint64_t overflows = 0;
   std::array<std::atomic<uint32_t>, 3> reads = {}; // By Source
};

// Ends what its copies still tell (Uploads)
void OnResetCommandBuffer(Objects& objects, VkCommandBuffer command_buffer);
void OnResetCommandPool(Objects& objects, VkCommandPool pool);
} // namespace Vulkan
} // namespace Tracking
} // namespace Luma
