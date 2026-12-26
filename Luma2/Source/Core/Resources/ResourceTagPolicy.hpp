#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "DeviceData/DeviceData.hpp"
#include "Resources/Resources.hpp"
#include "Utils/Hash.hpp"

namespace Luma {
namespace Resources {
namespace Database {
// A managed texture can itself be the source of a copy.
constexpr uint64_t CopyKey(uint64_t name_hash)
{
   return name_hash ^ "luma_entry_copy"_h;
}

// Persistent copy selection is separate from whether this frame produced a copy.
// Native reference pointers and their lifetime remain with each backend.
struct TagPolicy
{
   bool IsCopySelected() const { return copy_tagged; }

   void OnCopy(bool available)
   {
      copy_tagged = true;
      copied = available;
   }

   void OnReference() { copied = false; }

   void OnManagedAcquired() { copy_tagged = false; }

   void ClearFrame() { copied = false; }

   uint64_t SelectedOwnKey(uint64_t own) const { return copy_tagged ? CopyKey(own) : own; }

   bool HasOwn() const { return !copy_tagged || copied; }

   std::optional<uint64_t> AvailableOwnKey(uint64_t own) const
   {
      return HasOwn() ? std::optional(SelectedOwnKey(own)) : std::nullopt;
   }

private:
   bool copy_tagged = false;
   bool copied = false;
};

// The camera and the rest of a frame go with its motion vectors: nothing is generated without them
inline std::optional<FrameInfo> GetTaggedFrame(Device device, uint64_t name_hash)
{
   const DeviceData* const data = name_hash == Scene::MOTION_VECTORS ? Devices::Find(device) : nullptr;
   return data ? std::optional(data->GetFrameInfo()) : std::nullopt;
}

inline void SubmitFrame(Device device, const std::optional<FrameInfo>& tagged, bool at_once = false)
{
   if (DeviceData* const data = tagged ? Devices::Find(device) : nullptr)
      data->SetPresentedFrame(*tagged, at_once);
}

// A tag on what recorded it: a D3D11 deferred context, then its command list, or a D3D12 command list. Under the device's lock.
template <typename EntryResource>
struct RecordedTag
{
   uint32_t entry = 0;
   EntryResource resource; // Null if a reader at present can't take it
   std::optional<FrameInfo> frame; // GetTaggedFrame's
   bool submitted = false;
};

// Attached to that object, until it's recorded again
template <typename EntryResource>
struct ListTags
{
   std::vector<std::shared_ptr<RecordedTag<EntryResource>>> tags;

   void Add(std::shared_ptr<RecordedTag<EntryResource>> tag)
   {
      std::erase_if(tags, [&](const auto& older) { return older->entry == tag->entry; });
      tags.push_back(std::move(tag));
   }
};

// Games record a frame on some threads while another presents the one before it: present reads and clears only what was submitted
template <typename EntryResource>
struct FrameTags
{
   std::weak_ptr<RecordedTag<EntryResource>> recorded; // The entry's last tag, none for one that ran at once
   EntryResource submitted; // The last one submitted since the last present

   void Submit(RecordedTag<EntryResource>& tag)
   {
      tag.submitted = true;
      submitted = tag.resource;
   }

   bool IsNextFrame() const
   {
      const std::shared_ptr<const RecordedTag<EntryResource>> tag = recorded.lock();
      return tag && !tag->submitted;
   }
};
} // namespace Database
} // namespace Resources
} // namespace Luma
