#pragma once

#include <d3d11_1.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <cfloat>
#include <cstring>
#include <format>
#include <memory>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <include/reshade.hpp>
#include <source/com_ptr.hpp>

// Game draws redone with patched shaders (the motion vector ones, "motion_vector_patch.h"): swapping the shaders in and out, and
// uploading the extra constants they read.
namespace PatchedDraws
{
   // A patched shader left bound after its draw, with the game's shader it replaced (see "BindPatchedShader")
   template <typename T>
   struct BoundShader
   {
      T* patched = nullptr;
      com_ptr<T> game;
      // "BoundStates::BindPatchedShader"'s record ("recorded"), against which its later calls tell without a query whether "patched" is
      // still bound: its stage's bind events, the context's native binds and the shadow's resets when it bound it
      bool recorded = false;
      uint32_t stage_binds = 0;
      uint32_t native_state_changes = 0;
      uint32_t shadow_resets = 0;
   };

   template <typename T>
   com_ptr<T> GetBoundShader(ID3D11DeviceContext* native_device_context)
   {
      com_ptr<T> shader;
      if constexpr (std::is_same_v<T, ID3D11VertexShader>)
         native_device_context->VSGetShader(&shader, nullptr, nullptr);
      else
         native_device_context->PSGetShader(&shader, nullptr, nullptr);
      return shader;
   }

   template <typename T>
   void SetBoundShader(ID3D11DeviceContext* native_device_context, T* shader)
   {
      if constexpr (std::is_same_v<T, ID3D11VertexShader>)
         native_device_context->VSSetShader(shader, nullptr, 0);
      else
         native_device_context->PSSetShader(shader, nullptr, 0);
   }

   // Binds a patched shader and leaves it bound after the draw (set directly, bypassing Core's state tracking). If the game hasn't
   // bound another since, the next draw has the same original shader: it binds it again (a no-op) or puts the game's back first.
   template <typename T>
   void BindPatchedShader(ID3D11DeviceContext* native_device_context, T* patched, BoundShader<T>* bound)
   {
      com_ptr<T> current = GetBoundShader<T>(native_device_context);
      if (current.get() == patched)
         return;
      bound->game = std::move(current);
      bound->patched = patched;
      SetBoundShader(native_device_context, patched);
   }

   // Puts the game's shader back where a patched one is still bound, before a draw that must not use it
   template <typename T>
   void RestoreGameShader(ID3D11DeviceContext* native_device_context, BoundShader<T>* bound)
   {
      if (!bound->patched)
         return;
      if (GetBoundShader<T>(native_device_context).get() == bound->patched)
         SetBoundShader(native_device_context, bound->game.get());
      bound->patched = nullptr;
      bound->game.reset();
   }

   // A dynamic constant buffer holding "data", (re)created at its size; "copy_size" (non zero): only that much of it is written, the
   // buffer only grows (uploads of varying size to one slot)
   inline bool WriteDynamicConstants(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, com_ptr<ID3D11Buffer>* buffer, const void* data, UINT size, UINT copy_size = 0)
   {
      D3D11_BUFFER_DESC desc = {};
      if (*buffer)
         (*buffer)->GetDesc(&desc);
      // A trimmed upload ("copy_size") reuses any buffer big enough
      if (desc.ByteWidth < size || (copy_size == 0 && desc.ByteWidth != size))
      {
         buffer->reset();
         desc = {size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
         native_device->CreateBuffer(&desc, nullptr, &(*buffer));
      }
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (!*buffer || FAILED(native_device_context->Map(buffer->get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
         return false;
      std::memcpy(mapped.pData, data, copy_size == 0 ? size : copy_size);
      native_device_context->Unmap(buffer->get(), 0);
      return true;
   }

   // The previous frame's per-draw constants a patched draw reads: in a ring when the device supports constant buffer offsets (one map
   // for all of a draw's buffers, no renaming), else in a dynamic buffer per slot, renamed at every upload
   struct PreviousConstants
   {
      static constexpr UINT ring_size = 4 << 20;
      com_ptr<ID3D11Buffer> ring;
      // The immediate context (not referenced: it lives as long as the device). Only its binds use the ring: a deferred one would get
      // its constant buffers bound on this one, and must DISCARD its first Map of a buffer in each command list.
      ID3D11DeviceContext1* ring_context = nullptr;
      UINT ring_offset = 0;
      bool checked = false;
      std::vector<com_ptr<ID3D11Buffer>> buffers; // Without the ring, one per slot

      // Binds each "slots" pair's previous slot: its upload, or where there is none (null), its current buffer (zero motion).
      // "log_tag" names the game in the log line saying which of the two ways it uses. "read_sizes" (optional, 0 = all): the bytes of
      // each upload the shader reads ("DXBC::ConstantBufferBytes"), the ring gets only those.
      void Bind(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, std::span<const std::pair<uint32_t, uint32_t>> slots,
         std::span<const std::vector<uint8_t>* const> uploads, std::span<ID3D11Buffer* const> current, const char* log_tag, std::span<const UINT> read_sizes = {})
      {
         if (native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && !std::exchange(checked, true))
         {
            D3D11_FEATURE_DATA_D3D11_OPTIONS options = {};
            com_ptr<ID3D11DeviceContext1> context1;
            const D3D11_BUFFER_DESC desc = {ring_size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
            if (SUCCEEDED(native_device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options))) && options.ConstantBufferOffsetting &&
                options.MapNoOverwriteOnDynamicConstantBuffer && SUCCEEDED(native_device_context->QueryInterface(&context1)) &&
                SUCCEEDED(native_device->CreateBuffer(&desc, nullptr, &ring)))
            {
               ring_context = context1.get();
               ring_offset = ring_size; // The first write discards
            }
            reshade::log::message(reshade::log::level::info,
               std::format("[{} MV] previous constants {}", log_tag, ring ? "in a ring (constant buffer offsets)" : "in renamed buffers (no constant buffer offsets)").c_str());
         }

         constexpr size_t max_slots = 8;
         const size_t count = (std::min)(slots.size(), max_slots);
         assert(slots.size() <= max_slots && uploads.size() >= count && current.size() >= count);
         ID3D11Buffer* buffers_to_bind[max_slots];
         UINT bytes[max_slots] = {}, sizes[max_slots] = {};
         UINT total = 0;
         for (size_t i = 0; i < count; i++)
         {
            buffers_to_bind[i] = current[i];
            if (!uploads[i])
               continue;
            bytes[i] = UINT(uploads[i]->size());
            if (i < read_sizes.size() && read_sizes[i] != 0)
               bytes[i] = (std::min)(bytes[i], read_sizes[i]);
            // "FirstConstant" and "NumConstants" are multiples of 16 constants (256 bytes)
            total += sizes[i] = (bytes[i] + 255u) & ~255u;
         }
         if (ring && native_device_context == ring_context && total != 0 && total <= ring_size)
         {
            const bool restart = ring_offset + total > ring_size;
            D3D11_MAPPED_SUBRESOURCE mapped;
            if (SUCCEEDED(native_device_context->Map(ring.get(), 0, restart ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped)))
            {
               UINT offset = restart ? 0u : ring_offset;
               UINT first_constants[max_slots], constant_counts[max_slots];
               for (size_t i = 0; i < count; i++)
               {
                  if (!uploads[i])
                     continue;
                  std::memcpy(static_cast<uint8_t*>(mapped.pData) + offset, uploads[i]->data(), bytes[i]);
                  first_constants[i] = offset / 16;
                  constant_counts[i] = sizes[i] / 16;
                  offset += sizes[i];
               }
               native_device_context->Unmap(ring.get(), 0);
               ring_offset = offset;
               ID3D11Buffer* const ring_buffer = ring.get();
               for (size_t i = 0; i < count; i++)
               {
                  if (uploads[i])
                     ring_context->VSSetConstantBuffers1(slots[i].second, 1, &ring_buffer, &first_constants[i], &constant_counts[i]);
                  else
                     native_device_context->VSSetConstantBuffers(slots[i].second, 1, &buffers_to_bind[i]);
               }
               return;
            }
         }
         // Uploads of one slot vary in size (a whole copy, a trimmed one): its buffer only grows, and takes only what the shader reads
         buffers.resize(count);
         for (size_t i = 0; i < count; i++)
         {
            if (uploads[i] && bytes[i] != 0 && WriteDynamicConstants(native_device, native_device_context, std::addressof(buffers[i]), uploads[i]->data(), sizes[i], bytes[i]))
            {
               buffers_to_bind[i] = buffers[i].get();
            }
            native_device_context->VSSetConstantBuffers(slots[i].second, 1, &buffers_to_bind[i]);
         }
      }
   };

   // Pointer and "HashCombine" keys: one multiply spreads them over the buckets (std::hash runs FNV-1a on every byte)
   struct KeyHash
   {
      size_t operator()(uint64_t key) const noexcept
      {
         return size_t((key * 0x9E3779B97F4A7C15ull) >> 32);
      }
   };

   // CPU copies of the constant buffers the patched draws read their object and camera from (dgVoodoo's vc4), by buffer: a draw
   // registers its buffer ("Register", empty until its first upload), the buffer hooks copy every upload (a Map(WRITE_DISCARD) at its
   // Unmap, an UpdateSubresource), and a draw's constants are its buffer's latest upload ("Snapshot"). Unlocked: the buffer hooks and
   // the draws are all calls on the immediate context, which D3D11 requires its caller to serialize (dgVoodoo has no deferred
   // contexts); only "Restart" and "MayBeRegistered" may come from another thread. A game whose hooks can run on other threads (a
   // destroyed buffer's release, its present) holds its own lock around every other call, taken only for "MayBeRegistered" buffers.
   struct ObjectConstants
   {
      using Copy = std::shared_ptr<const std::vector<uint8_t>>;
      struct Entry
      {
         // The last upload, rewritten in place: dgVoodoo maps a vc4 buffer for most draws, patched ones or not
         std::vector<uint8_t> latest;
         Copy copy;               // "latest" whole, for the draws since that upload reading all of it (skinned: shared; made by the first)
         Copy trimmed_copy;       // The same for the last trimmed size asked: a game's draws mostly outnumber its uploads
         void* mapped = nullptr;  // The real pointer of a Map redirected to "latest", until its Unmap
         UINT size = 0;           // The buffer's
         uint32_t generation = 0; // "generation" at the upload: an older one predates a pause of the hooks
      };
      std::unordered_map<uint64_t, Entry, KeyHash> entries;
      // Raised when the hooks restart ("Restart"): the uploads they missed make every older "latest" stale. A counter rather than
      // emptying the entries, which the frame's thread owns (dgVoodoo may present from another thread).
      std::atomic<uint32_t> generation = 1;
      uint32_t open_maps = 0; // Maps redirected to "latest" and not unmapped yet: most Unmaps skip the lookup
      // The first registered buffers and their entries (a node's address stays while the map grows), so a buffer hook finds them
      // without a lookup. With more registered, or "filter" off, every buffer takes the map lookup. The handles are read lock free
      // ("MayBeRegistered"); an unregistered buffer's slot holds "free_slot" until the next registration takes it.
      static constexpr uint32_t max_filtered = 32;
      static constexpr uint64_t free_slot = 1; // Never a handle
      std::array<std::atomic<uint64_t>, max_filtered> filtered_handles = {};
      std::array<Entry*, max_filtered> filtered_entries = {};
      std::atomic<uint32_t> filtered_count = 0;
      std::atomic<bool> filter_overflow = false;
      // Every pooled copy, and by size those nobody held anymore at the last "TrimPool" (taken by the next copies of that size)
      std::vector<std::shared_ptr<std::vector<uint8_t>>> pool;
      std::unordered_map<size_t, std::vector<uint32_t>> pool_free;
      size_t made = 0; // Copies asked for since the last "TrimPool"
      // A/B of the CPU savings (development toggles)
      bool filter = true;
      bool pooled = true;

      // False if the buffer surely isn't registered. Lock free, from any thread: a game's buffer hooks skip the game's other buffers
      // before taking its lock.
      bool MayBeRegistered(uint64_t handle) const
      {
         if (!filter || filter_overflow.load(std::memory_order_acquire))
            return true;
         const uint32_t count = filtered_count.load(std::memory_order_acquire);
         for (uint32_t i = 0; i < count; i++)
         {
            if (filtered_handles[i].load(std::memory_order_acquire) == handle)
               return true;
         }
         return false;
      }

      // The registered buffer's entry, null if the buffer isn't one
      Entry* Find(uint64_t handle)
      {
         if (filter && !filter_overflow.load(std::memory_order_relaxed))
         {
            const uint32_t count = filtered_count.load(std::memory_order_relaxed);
            for (uint32_t i = 0; i < count; i++)
            {
               if (filtered_handles[i].load(std::memory_order_relaxed) == handle)
                  return filtered_entries[i];
            }
            return nullptr;
         }
         const auto it = entries.find(handle);
         return (it != entries.end() ? &it->second : nullptr);
      }

      // The buffer's entry, registered (and filtered while there is room) on its first draw; "added" (optional) tells which
      Entry& Register(ID3D11Buffer* buffer, bool* added = nullptr)
      {
         const uint64_t handle = reinterpret_cast<uint64_t>(buffer);
         Entry* entry = Find(handle);
         if (added)
            *added = !entry;
         if (entry)
            return *entry;
         entry = &entries[handle];
         D3D11_BUFFER_DESC desc;
         buffer->GetDesc(&desc);
         entry->size = desc.ByteWidth;
         // An unregistered buffer's slot, else the next one (the entry before the handle, which "Find" reads first)
         const uint32_t count = filtered_count.load(std::memory_order_relaxed);
         uint32_t slot = 0;
         while (slot < count && filtered_handles[slot].load(std::memory_order_relaxed) != free_slot)
            slot++;
         if (slot < max_filtered)
         {
            filtered_entries[slot] = entry;
            filtered_handles[slot].store(handle, std::memory_order_release);
            if (slot == count)
               filtered_count.store(count + 1, std::memory_order_release);
         }
         else
         {
            filter_overflow.store(true, std::memory_order_release);
         }
         return *entry;
      }

      // A destroyed buffer leaves the entries and the filter (its address can come back as another buffer, of another size); the
      // copies the draws took stay theirs. True if it was registered.
      bool Unregister(uint64_t handle)
      {
         if (entries.erase(handle) == 0)
            return false;
         const uint32_t count = filtered_count.load(std::memory_order_relaxed);
         for (uint32_t i = 0; i < count; i++)
         {
            if (filtered_handles[i].load(std::memory_order_relaxed) == handle)
            {
               filtered_handles[i].store(free_slot, std::memory_order_release);
               break;
            }
         }
         return true;
      }

      // The entry's last upload, null if there was none since the last "Restart"
      const std::vector<uint8_t>* Latest(const Entry& entry) const
      {
         return (entry.generation == generation ? &entry.latest : nullptr);
      }

      // A copy of "size" bytes from "bytes": one nobody held anymore at the last "TrimPool", else a new one
      Copy NewCopy(const uint8_t* bytes, size_t size)
      {
         made++;
         if (const auto free_copies = pool_free.find(size); pooled && free_copies != pool_free.end() && !free_copies->second.empty())
         {
            auto copy = pool[free_copies->second.back()];
            free_copies->second.pop_back();
            std::memcpy(copy->data(), bytes, size);
            return copy;
         }
         auto copy = std::make_shared<std::vector<uint8_t>>(bytes, bytes + size);
         if (pooled)
            pool.push_back(copy);
         return copy;
      }

      // What a draw keeps of its buffer's latest upload: the bytes its vertex shader reads ("read_size", "DXBC::ConstantBufferBytes";
      // at least "min_size"; 0: all), a copy of its own, or the entry's one copy for the draws reading all of it. Null without an
      // upload since the last "Restart".
      Copy Snapshot(Entry& entry, size_t read_size = 0, size_t min_size = 0)
      {
         if (!Latest(entry))
            return nullptr;
         const size_t size = entry.latest.size();
         const size_t copied = (read_size != 0 ? std::clamp<size_t>(read_size, (std::min)(min_size, size), size) : size);
         if (copied < size)
         {
            // Shared by the draws between two uploads reading the same bytes: RE4's 13.5k draws a frame come from 560 uploads, and a
            // copy each cost a cache miss per draw, a ring upload each and 40k pooled copies
            if (!entry.trimmed_copy || entry.trimmed_copy->size() != copied)
               entry.trimmed_copy = NewCopy(entry.latest.data(), copied);
            return entry.trimmed_copy;
         }
         if (!entry.copy)
            entry.copy = NewCopy(entry.latest.data(), size);
         return entry.copy;
      }

      // The "map_buffer_region" event: a registered buffer mapped for a whole rewrite is written to its "latest" instead of "*data"
      // until its Unmap. A mapped pointer must not be read back: AMD's is write-combined, a 4 KB copy took 28 us per draw there. A
      // partial or appending write (the copies would miss it) leaves the entry's "mapped" null. Null if the buffer isn't registered.
      Entry* OnMap(uint64_t handle, uint64_t offset, reshade::api::map_access access, void** data)
      {
         Entry* const entry = Find(handle);
         if (!entry)
            return nullptr;
         entry->mapped = nullptr;
         if (access == reshade::api::map_access::write_discard && offset == 0)
         {
            // Resized, not cleared: whatever the game leaves unwritten keeps the last upload
            entry->latest.resize(entry->size);
            entry->mapped = std::exchange(*data, entry->latest.data());
            open_maps++;
         }
         return entry;
      }

      // The "unmap_buffer_region" event, before the Unmap: a redirected Map's write reaches the buffer. True if there was one. Must run
      // even with motion vectors just turned off (the game wrote only to "latest"), so hooks don't gate it on that.
      bool OnUnmap(uint64_t handle)
      {
         if (open_maps == 0)
            return false;
         Entry* const entry = Find(handle);
         if (!entry || !entry->mapped)
            return false;
         std::memcpy(std::exchange(entry->mapped, nullptr), entry->latest.data(), entry->size);
         open_maps--;
         entry->copy.reset();
         entry->trimmed_copy.reset();
         entry->generation = generation;
         return true;
      }

      // The "update_buffer_region" event (before the UpdateSubresource runs; the signed ReShade doesn't raise it): a partial update is
      // merged into the last upload, else into zeros. True if copied.
      bool OnUpdate(uint64_t handle, const void* data, uint64_t offset, uint64_t size)
      {
         Entry* const entry = Find(handle);
         if (!entry || offset >= entry->size)
            return false;
         const uint32_t current = generation;
         if (entry->latest.size() != entry->size || entry->generation != current)
            entry->latest.assign(entry->size, 0);
         std::memcpy(entry->latest.data() + offset, data, size_t((std::min)(size, uint64_t(entry->size) - offset)));
         entry->copy.reset();
         entry->trimmed_copy.reset();
         entry->generation = current;
         return true;
      }

      // The hooks restart after a pause (motion vectors off, the hooks unregistered): every upload so far is stale. Any thread.
      void Restart()
      {
         generation++;
      }

      // At present: the pooled copies only the pool holds (superseded, no object or camera keeps them) are free for the next ones, as
      // many as were asked for since the last call ("active", else none): frames without a scene (loading, videos, menus) would keep
      // their peak otherwise
      void TrimPool(bool active)
      {
         size_t kept_free = (active ? std::exchange(made, 0) : 0);
         std::erase_if(pool, [&](const auto& copy)
            {
               if (copy.use_count() != 1)
                  return false;
               if (kept_free == 0)
                  return true;
               kept_free--;
               return false; });
         for (auto& [size, free_copies] : pool_free)
         {
            free_copies.clear();
         }
         for (uint32_t i = 0; i < uint32_t(pool.size()); i++)
         {
            if (pool[i].use_count() == 1)
               pool_free[pool[i]->size()].push_back(i);
         }
      }

      void ReleasePool()
      {
         pool.clear();
         pool_free.clear();
      }

      // Frees the uploads (the buffers stay registered and filtered, their draws uncopied until the next upload). Only from the thread
      // of the buffer hooks.
      void ReleaseUploads()
      {
         for (auto& [buffer, entry] : entries)
         {
            std::vector<uint8_t>().swap(entry.latest);
            entry.copy.reset();
            entry.trimmed_copy.reset();
            entry.mapped = nullptr;
         }
      }
   };

   // The bound render targets and depth (not referenced: a view lives while bound)
   struct TargetViews
   {
      ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
      ID3D11DepthStencilView* dsv = nullptr;
      bool operator==(const TargetViews&) const = default;
   };

   // The immediate context's blend and depth stencil states, the vertex shader's "object_slot" constant buffer, the input layout,
   // vertex buffer 0 and the index buffer as the game last bound them (the bind hooks below), so the draw hooks don't query them (an
   // AddRef and a Release each, several per draw). Not referenced: an object lives while bound. Luma's own passes bind theirs natively
   // and put the game's back. "tracked" is false after a bind this can't read (another add-on's combined pipeline): queried then.
   template <uint32_t object_slot, uint32_t jitter_slot = UINT32_MAX, uint32_t previous_slot = UINT32_MAX>
   struct BoundStates
   {
      static constexpr uint32_t object_buffer_slot = object_slot;
      static constexpr uint32_t jitter_buffer_slot = jitter_slot;
      static constexpr uint32_t previous_buffer_slot = previous_slot;

      ID3D11BlendState* blend_state = nullptr;
      ID3D11DepthStencilState* depth_stencil_state = nullptr;
      ID3D11Buffer* object_buffer = nullptr;
      ID3D11InputLayout* input_layout = nullptr;
      ID3D11Buffer* vertex_buffer = nullptr;
      UINT vertex_offset = 0;
      UINT vertex_stride = 0;
      ID3D11Buffer* index_buffer = nullptr;
      UINT index_offset = 0;
      bool tracked = true;
      // The patched draws' jitter buffer is still bound at "jitter_slot" (a game bind over it resets it)
      bool jitter_bound = false;
      // The same for the last previous constants bound at "previous_slot": a draw with the same ones skips their upload
      bool previous_bound = false;
      // Development toggles: "tracking" off queries every time; "check" queries too, counting the tracked objects that weren't the
      // bound ones in "mismatches"
      bool tracking = true;
      bool check = false;
      uint32_t mismatches = 0;
      // "DepthTested"'s last state and its result (see "ResetDepthTest")
      ID3D11DepthStencilState* depth_test_state = nullptr;
      bool depth_test = true;
      bool stencil_test = false; // Of "depth_test_state", see "StencilTested"
      bool depth_write = true;   // Of "depth_test_state", see "DepthWritten"
      // Opt-in, a game's (off: every read queries): "Targets" and the "BindPatchedShader"/"RestoreGameShader" members skip their
      // queries while nothing could have changed what they read. A bind event's handles aren't the bound objects: Core binds its
      // upgraded mirrors for the game's targets (in its own event, and natively at inline upgrades) and its clones for the game's
      // shaders. So the cache holds what a query returned (or what the patched draws bound), and only the bind events and the
      // context's native binds ("CommandListData::native_state_changes") invalidate it.
      bool shadow_targets_and_shaders = false;
      // The immediate context's bind events by state ("OnBindRenderTargetsAndDepthStencil", "OnBindPipeline"), and "ResetShadow"s
      uint32_t target_binds = 0;
      uint32_t vertex_shader_binds = 0;
      uint32_t pixel_shader_binds = 0;
      uint32_t shadow_resets = 0;
      TargetViews requested_targets; // The last target bind event's views
      // The targets as last queried or set ("Targets", "SetRenderTargets"): still bound while no bind event and no native bind came
      // since ("known_target_binds", "known_native_state_changes")
      TargetViews known_targets;
      bool targets_known = false;
      uint32_t known_target_binds = 0;
      uint32_t known_native_state_changes = 0;
      // A query's result after a bind event, by that event's views and Core's mirror replacements ("Targets"' "replaced_views"):
      // dgVoodoo binds the same targets again before most draws, which then need no query. Its views are only handed out again while
      // the same game views are bound, which keeps the mirrors among them alive.
      TargetViews memo_requested;
      TargetViews memo_targets;
      uint32_t memo_replaced_views = 0;
      bool memo_known = false;

      // A bound object: "object" (its tracked binding), else what "query" writes to its argument (an object pointer to take over)
      template <typename T, typename Query>
      T* Get(T* object, const Query& query)
      {
         if (tracking && tracked && !check)
            return object;
         com_ptr<T> queried;
         query(&queried);
         if (check && tracked && queried.get() != object)
            mismatches++;
         return queried.get();
      }

      ID3D11BlendState* BlendState(ID3D11DeviceContext* native_device_context)
      {
         return Get(blend_state, [&](ID3D11BlendState** state)
            { native_device_context->OMGetBlendState(state, nullptr, nullptr); });
      }
      ID3D11DepthStencilState* DepthStencilState(ID3D11DeviceContext* native_device_context)
      {
         return Get(depth_stencil_state, [&](ID3D11DepthStencilState** state)
            { native_device_context->OMGetDepthStencilState(state, nullptr); });
      }
      ID3D11Buffer* ObjectBuffer(ID3D11DeviceContext* native_device_context)
      {
         return Get(object_buffer, [&](ID3D11Buffer** buffer)
            { native_device_context->VSGetConstantBuffers(object_slot, 1, buffer); });
      }
      ID3D11InputLayout* InputLayout(ID3D11DeviceContext* native_device_context)
      {
         return Get(input_layout, [&](ID3D11InputLayout** layout)
            { native_device_context->IAGetInputLayout(layout); });
      }
      // The buffers with their offsets and vertex stride (optional): queried with them, else tracked with them
      ID3D11Buffer* VertexBuffer(ID3D11DeviceContext* native_device_context, UINT* offset = nullptr, UINT* stride = nullptr)
      {
         UINT queried_offset = vertex_offset;
         UINT queried_stride = vertex_stride;
         ID3D11Buffer* const buffer = Get(vertex_buffer, [&](ID3D11Buffer** queried)
            { native_device_context->IAGetVertexBuffers(0, 1, queried, &queried_stride, &queried_offset); });
         if (offset)
            *offset = queried_offset;
         if (stride)
            *stride = queried_stride;
         return buffer;
      }
      ID3D11Buffer* IndexBuffer(ID3D11DeviceContext* native_device_context, UINT* offset = nullptr)
      {
         UINT queried_offset = index_offset;
         ID3D11Buffer* const buffer = Get(index_buffer, [&](ID3D11Buffer** queried)
            {
               DXGI_FORMAT format;
               native_device_context->IAGetIndexBuffer(queried, &format, &queried_offset); });
         if (offset)
            *offset = queried_offset;
         return buffer;
      }

      // The bound depth stencil state tests depth (meshes do; full screen passes and composites don't), cached by state
      bool DepthTested(ID3D11DeviceContext* native_device_context)
      {
         ID3D11DepthStencilState* const state = DepthStencilState(native_device_context);
         if (state != depth_test_state)
         {
            D3D11_DEPTH_STENCIL_DESC depth_desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
            if (state)
               state->GetDesc(&depth_desc);
            depth_test = depth_desc.DepthEnable;
            stencil_test = depth_desc.StencilEnable;
            depth_write = depth_desc.DepthEnable && depth_desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
            depth_test_state = state;
         }
         return depth_test;
      }
      // The bound depth stencil state tests the stencil, cached with "DepthTested"
      bool StencilTested(ID3D11DeviceContext* native_device_context)
      {
         DepthTested(native_device_context);
         return stencil_test;
      }
      // The bound depth stencil state writes depth, cached with "DepthTested"
      bool DepthWritten(ID3D11DeviceContext* native_device_context)
      {
         DepthTested(native_device_context);
         return depth_write;
      }
      // Forgets "DepthTested"'s cached state (when the scene opens: a released state's address comes back for another)
      void ResetDepthTest()
      {
         depth_test_state = nullptr;
         depth_test = true;
         stencil_test = false;
         depth_write = true;
      }

      // The bound targets: the cached ones while valid (see "shadow_targets_and_shaders"), else queried. "native_state_changes" is the
      // context's; "replaced_views" which of the bound views Core replaced with its upgraded mirrors at the last bind (a bit per
      // target slot, bit 8 the depth): a mirror created since a memoized bind changes it.
      const TargetViews& Targets(ID3D11DeviceContext* native_device_context, uint32_t native_state_changes, uint32_t replaced_views)
      {
         // Without a native bind since the last read only bind events changed the targets, and the device holds what the last one
         // bound (its views, or Core's mirrors of them)
         const bool shadowed = shadow_targets_and_shaders && tracking && tracked && targets_known && native_state_changes == known_native_state_changes;
         const bool rebound = target_binds != known_target_binds;
         bool cached = shadowed && !rebound;
         if (shadowed && rebound && memo_known && memo_requested == requested_targets && memo_replaced_views == replaced_views)
         {
            known_targets = memo_targets;
            cached = true;
         }
         known_target_binds = target_binds;
         if (cached && !check)
            return known_targets;
         com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         TargetViews queried;
         for (UINT slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
         {
            queried.rtvs[slot] = rtvs[slot].get();
         }
         queried.dsv = dsv.get();
         if (cached && queried != known_targets)
         {
            mismatches++;
         }
         if (shadowed && rebound)
         {
            memo_requested = requested_targets;
            memo_targets = queried;
            memo_replaced_views = replaced_views;
            memo_known = true;
         }
         known_targets = queried;
         targets_known = true;
         known_native_state_changes = native_state_changes;
         return known_targets;
      }

      // Binds targets natively, keeping the cached ones equal to the device: every native target bind of the patched draws goes here
      void SetRenderTargets(ID3D11DeviceContext* native_device_context, UINT count, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv)
      {
         native_device_context->OMSetRenderTargets(count, rtvs, dsv);
         if (!targets_known)
            return;
         known_targets = {};
         std::copy_n(rtvs, count, known_targets.rtvs);
         known_targets.dsv = dsv;
         known_target_binds = target_binds;
      }

      // Forgets the cached targets and the patched shaders' records (the scene opens, its resources go): their next reads query
      void ResetShadow()
      {
         targets_known = false;
         memo_known = false;
         shadow_resets++;
      }

      template <typename T>
      uint32_t StageBinds() const
      {
         if constexpr (std::is_same_v<T, ID3D11VertexShader>)
            return vertex_shader_binds;
         else
            return pixel_shader_binds;
      }

      // The record "BindPatchedShader" left in "bound" applies: the shadow is on and wasn't reset since
      template <typename T>
      bool Recorded(const BoundShader<T>& bound) const
      {
         return shadow_targets_and_shaders && tracking && tracked && bound.patched && bound.recorded && bound.shadow_resets == shadow_resets;
      }

      // "PatchedDraws::BindPatchedShader" without its query while the patched shader it left bound still is: no bind event of its
      // stage and no native bind came since (see "shadow_targets_and_shaders")
      template <typename T>
      void BindPatchedShader(ID3D11DeviceContext* native_device_context, T* patched, BoundShader<T>* bound, uint32_t native_state_changes)
      {
         if (Recorded(*bound) && bound->stage_binds == StageBinds<T>() && bound->native_state_changes == native_state_changes)
         {
            if (!check || GetBoundShader<T>(native_device_context).get() == bound->patched)
            {
               // Over the last patched shader: the game's one under it stays the one to put back
               if (bound->patched != patched)
               {
                  SetBoundShader(native_device_context, patched);
                  bound->patched = patched;
               }
               return;
            }
            mismatches++;
         }
         PatchedDraws::BindPatchedShader(native_device_context, patched, bound);
         bound->recorded = true;
         bound->stage_binds = StageBinds<T>();
         bound->native_state_changes = native_state_changes;
         bound->shadow_resets = shadow_resets;
      }

      // "PatchedDraws::RestoreGameShader" likewise. After a bind event of its stage the patched shader is gone (the game bound its own,
      // or Core its clone): nothing to put back.
      template <typename T>
      void RestoreGameShader(ID3D11DeviceContext* native_device_context, BoundShader<T>* bound, uint32_t native_state_changes)
      {
         const bool rebound = bound->stage_binds != StageBinds<T>();
         if (Recorded(*bound) && (rebound || bound->native_state_changes == native_state_changes))
         {
            if (!check || (GetBoundShader<T>(native_device_context).get() == bound->patched) != rebound)
            {
               if (!rebound)
               {
                  SetBoundShader(native_device_context, bound->game.get());
               }
               bound->patched = nullptr;
               bound->game.reset();
               return;
            }
            mismatches++;
         }
         PatchedDraws::RestoreGameShader(native_device_context, bound);
      }
   };

   // "BoundStates"' ReShade events. "get" gives a command list's states, null unless it's the immediate context's ("is_primary").
   // "bind_pipeline": ReShade raises one per state, and a reset binds none to every stage.
   template <auto get>
   void OnBindPipeline(reshade::api::command_list* cmd_list, reshade::api::pipeline_stage stages, reshade::api::pipeline pipeline)
   {
      using reshade::api::pipeline_stage;
      if ((stages & (pipeline_stage::output_merger | pipeline_stage::depth_stencil | pipeline_stage::vertex_shader | pipeline_stage::pixel_shader | pipeline_stage::input_assembler)) == 0)
         return;
      auto* const states = get(cmd_list);
      if (!states)
         return;
      if ((stages & pipeline_stage::input_assembler) != 0)
      {
         if (stages == pipeline_stage::input_assembler)
         {
            states->input_layout = reinterpret_cast<ID3D11InputLayout*>(pipeline.handle);
         }
         else if (pipeline.handle == 0)
         {
            states->input_layout = nullptr;
         }
         else
         {
            states->tracked = false;
         }
      }
      // Any bind to a shader stage (a reset, another add-on's combined pipeline too) replaces a patched shader left bound there
      if ((stages & pipeline_stage::vertex_shader) != 0)
      {
         states->vertex_shader_binds++;
      }
      if ((stages & pipeline_stage::pixel_shader) != 0)
      {
         states->pixel_shader_binds++;
      }
      if ((stages & (pipeline_stage::output_merger | pipeline_stage::depth_stencil)) == 0)
         return;
      if (stages == pipeline_stage::output_merger)
      {
         states->blend_state = reinterpret_cast<ID3D11BlendState*>(pipeline.handle);
      }
      else if (stages == pipeline_stage::depth_stencil)
      {
         states->depth_stencil_state = reinterpret_cast<ID3D11DepthStencilState*>(pipeline.handle);
      }
      else if (pipeline.handle == 0)
      {
         states->blend_state = nullptr;
         states->depth_stencil_state = nullptr;
      }
      else
      {
         states->tracked = false;
      }
   }

   // "bind_render_targets_and_depth_stencil" (a reset raises one with none bound): the views the game bound, see
   // "BoundStates::Targets"
   template <auto get>
   void OnBindRenderTargetsAndDepthStencil(reshade::api::command_list* cmd_list, uint32_t count, const reshade::api::resource_view* rtvs, reshade::api::resource_view dsv)
   {
      auto* const states = get(cmd_list);
      if (!states)
         return;
      for (uint32_t slot = 0; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         states->requested_targets.rtvs[slot] = (slot < count ? reinterpret_cast<ID3D11RenderTargetView*>(rtvs[slot].handle) : nullptr);
      }
      states->requested_targets.dsv = reinterpret_cast<ID3D11DepthStencilView*>(dsv.handle);
      states->target_binds++;
   }

   // "push_descriptors": the object slot's binding; a game bind over the jitter slot has the jitter bound again ("jitter_bound")
   template <auto get>
   void OnPushConstantBuffers(reshade::api::command_list* cmd_list, reshade::api::shader_stage stages, reshade::api::pipeline_layout layout, uint32_t layout_param, const reshade::api::descriptor_table_update& update)
   {
      using States = std::remove_pointer_t<decltype(get(cmd_list))>;
      constexpr uint32_t slot = States::object_buffer_slot;
      constexpr uint32_t jitter_slot = States::jitter_buffer_slot;
      constexpr uint32_t previous_slot = States::previous_buffer_slot;
      const auto covers = [&](uint32_t binding)
      { return binding >= update.binding && binding < update.binding + update.count; };
      if ((stages & reshade::api::shader_stage::vertex) == 0 || update.type != reshade::api::descriptor_type::constant_buffer || (!covers(slot) && (jitter_slot == UINT32_MAX || !covers(jitter_slot)) && (previous_slot == UINT32_MAX || !covers(previous_slot))))
         return;
      States* const states = get(cmd_list);
      if (!states)
         return;
      if (jitter_slot != UINT32_MAX && covers(jitter_slot))
      {
         states->jitter_bound = false;
      }
      if (previous_slot != UINT32_MAX && covers(previous_slot))
      {
         states->previous_bound = false;
      }
      if (covers(slot))
      {
         const auto* const ranges = static_cast<const reshade::api::buffer_range*>(update.descriptors);
         states->object_buffer = reinterpret_cast<ID3D11Buffer*>(ranges[slot - update.binding].buffer.handle);
      }
   }

   // "bind_vertex_buffers": vertex buffer 0's binding
   template <auto get>
   void OnBindVertexBuffers(reshade::api::command_list* cmd_list, uint32_t first, uint32_t count, const reshade::api::resource* buffers, const uint64_t* offsets, const uint32_t* strides)
   {
      if (first != 0 || count == 0)
         return;
      if (auto* const states = get(cmd_list))
      {
         states->vertex_buffer = reinterpret_cast<ID3D11Buffer*>(buffers[0].handle);
         states->vertex_offset = UINT(offsets[0]);
         states->vertex_stride = (strides ? strides[0] : 0u);
      }
   }

   // "bind_index_buffer"
   template <auto get>
   void OnBindIndexBuffer(reshade::api::command_list* cmd_list, reshade::api::resource buffer, uint64_t offset, uint32_t index_size)
   {
      if (auto* const states = get(cmd_list))
      {
         states->index_buffer = reinterpret_cast<ID3D11Buffer*>(buffer.handle);
         states->index_offset = UINT(offset);
      }
   }

   // An object's world transform, the tie-break between the motion vector draws sharing a draw key (props): its axes and translation
   // (3x4). The translation alone ties for modular pieces that share a pivot and differ only by rotation (BL2's arches).
   using ObjectTransform = std::array<float, 12>;

   // A row vector matrix's (UE3's LocalToWorld) first three rows' xyz and its translation row's, from its first row
   inline ObjectTransform ReadRowVectorTransform(const uint8_t* first_row)
   {
      ObjectTransform transform;
      for (size_t row = 0; row < 4; row++)
      {
         std::memcpy(transform.data() + row * 3, first_row + row * 16, 3 * sizeof(float));
      }
      return transform;
   }

   // Squared distance between two objects' transforms: the nearest is the same object a frame earlier
   inline float TransformDistance(const ObjectTransform& a, const ObjectTransform& b)
   {
      float distance = 0.f;
      for (size_t i = 0; i < a.size(); i++)
      {
         distance += (a[i] - b[i]) * (a[i] - b[i]);
      }
      return distance;
   }

   // A draw key and an exact transform, mixed into the key's hash: equal transforms (operator==) hash equally, -0 as 0 (a denormal
   // equal to 0 under DAZ doesn't: its lookup misses and the scan finds it). 32 bit FNV-1a (a 64 bit multiply is a call on x86) in
   // four independent lanes in registers, folded at the end: one chain of 12 dependent multiplies with a float compare each cost RE4
   // 0.2 ms a frame (13k draws).
   inline uint64_t TransformHash(uint64_t key, const ObjectTransform& transform)
   {
      constexpr uint32_t FNV_OFFSET = 2166136261u;
      constexpr uint32_t FNV_PRIME = 16777619u;
      static_assert(std::tuple_size_v<ObjectTransform> % 4 == 0);
      const auto bits = [&transform](size_t i)
      {
         uint32_t value;
         std::memcpy(&value, &transform[i], sizeof(value));
         return ((value << 1) == 0 ? 0u : value);
      };
      uint32_t lane_0 = FNV_OFFSET, lane_1 = FNV_OFFSET, lane_2 = FNV_OFFSET, lane_3 = FNV_OFFSET;
      for (size_t i = 0; i < transform.size(); i += 4)
      {
         lane_0 = (lane_0 ^ bits(i)) * FNV_PRIME;
         lane_1 = (lane_1 ^ bits(i + 1)) * FNV_PRIME;
         lane_2 = (lane_2 ^ bits(i + 2)) * FNV_PRIME;
         lane_3 = (lane_3 ^ bits(i + 3)) * FNV_PRIME;
      }
      uint32_t hash = FNV_OFFSET;
      for (const uint32_t lane : {lane_0, lane_1, lane_2, lane_3})
      {
         hash = (hash ^ lane) * FNV_PRIME;
      }
      return key ^ ((uint64_t(hash) << 32) | hash);
   }

   // A frame's motion vector objects by draw key and exact transform, for "FindNearest": the same object a frame later is nearly
   // always at distance 0, found here without scanning its key's candidates. That scan is quadratic in the copies of one mesh: TW2's
   // foliage with a long view distance (thousands of one tree) fell to 4 fps. Filled as the frame draws ("Add", the object's index
   // in its key's list), hashed once it's last frame's ("Seal", deferred to the first "Find": a frame whose draws all match by their
   // draw order never builds the table). Reused: no allocation once grown.
   struct ExactTransformIndex
   {
      std::vector<std::pair<uint64_t, uint32_t>> entries; // "TransformHash", index; as drawn
      // Open addressing over "entries" (entry + 1, 0: free), built on demand by the const "Find" (one thread: the draws'). A table
      // rather than a sort: sorting RE4's 13.5k entries took 0.8 ms a frame.
      mutable std::vector<uint32_t> slots;
      mutable bool built = false;

      void Add(uint64_t key, const ObjectTransform& transform, size_t index)
      {
         entries.emplace_back(TransformHash(key, transform), uint32_t(index));
         built = false;
      }
      void Seal()
      {
         built = false;
      }
      // The first object drawn with this key and hash (another transform on a hash collision), UINT32_MAX if none: the one
      // "FindNearest"'s scan picks at distance 0
      uint32_t Find(uint64_t key, const ObjectTransform& transform) const
      {
         if (!built)
         {
            slots.assign(std::bit_ceil(entries.size() * 2 + 1), 0);
            for (uint32_t entry = 0; entry < uint32_t(entries.size()); entry++)
            {
               // A hash drawn before keeps its slot
               if (uint32_t& slot = Slot(entries[entry].first); slot == 0)
               {
                  slot = entry + 1;
               }
            }
            built = true;
         }
         const uint32_t slot = Slot(TransformHash(key, transform));
         return (slot != 0 ? entries[slot - 1].second : UINT32_MAX);
      }

   private:
      // The hash's slot, else the free one it would take
      uint32_t& Slot(uint64_t hash) const
      {
         const size_t mask = slots.size() - 1;
         size_t slot = size_t(hash) & mask;
         while (slots[slot] != 0 && entries[slots[slot] - 1].first != hash)
         {
            slot = (slot + 1) & mask;
         }
         return slots[slot];
      }
   };

   // The candidate (an object of last frame with the same draw key) nearest to "transform" among those "compatible" accepts (same
   // constants layout); null if none. At distance 0 the same object, else the nearest guess.
   template <typename Object, typename Compatible>
   const Object* FindNearest(const std::vector<Object>& candidates, const ObjectTransform& transform, Compatible compatible)
   {
      const Object* match = nullptr;
      float nearest = FLT_MAX;
      for (const Object& candidate : candidates)
      {
         if (!compatible(candidate))
            continue;
         const float distance = TransformDistance(candidate.transform, transform);
         if (distance < nearest)
         {
            nearest = distance;
            match = &candidate;
            // Nothing is nearer, and a later tie wouldn't replace it
            if (distance == 0.f)
               break;
         }
      }
      return match;
   }

   // The same, with last frame's "exact" index of the candidates (sealed): the scan only runs for objects not drawn last frame with
   // this transform (moved, skinned, streamed in)
   template <typename Object, typename Compatible>
   const Object* FindNearest(const std::vector<Object>& candidates, const ExactTransformIndex& exact, uint64_t key, const ObjectTransform& transform, Compatible compatible)
   {
      if (const uint32_t index = exact.Find(key, transform); index < candidates.size())
      {
         const Object& candidate = candidates[index];
         if (candidate.transform == transform && compatible(candidate))
            return &candidate;
      }
      return FindNearest(candidates, transform, compatible);
   }

   // The same, trying first the candidates drawn at this draw's place in its key's order ("order": the key's draws before it this
   // frame) and its neighbors (an object streamed in or out shifts the rest by one): a game draws a key's copies in the same order
   // every frame, so the index (its sort) is only needed for a long list. Among copies with identical transforms (an ambiguous
   // tie-break) this picks the one at the draw's place, not the first.
   template <typename Object, typename Compatible>
   const Object* FindNearest(const std::vector<Object>& candidates, size_t order, const ExactTransformIndex& exact, uint64_t key, const ObjectTransform& transform, Compatible compatible)
   {
      for (const size_t place : {order, order + 1, order - 1}) // order - 1 wraps past the end at 0
      {
         if (place >= candidates.size())
            continue;
         const Object& candidate = candidates[place];
         if (candidate.transform == transform && compatible(candidate))
            return &candidate;
      }
      // ponytail: short lists scan, as fast as the index without its sort
      constexpr size_t SCAN_LIMIT = 32;
      if (candidates.size() <= SCAN_LIMIT)
         return FindNearest(candidates, transform, compatible);
      return FindNearest(candidates, exact, key, transform, compatible);
   }

   // A game's motion vector objects (each with a "transform") by draw key, this frame's and last frame's, with their exact transform
   // indices kept in step: the lists and the indices only change together here, so no draw falls back to the quadratic scan.
   template <typename Object, typename Hash = std::hash<uint64_t>>
   class FrameObjects
   {
   public:
      using Map = std::unordered_map<uint64_t, std::vector<Object>, Hash>;

      // Kept as drawn for the next frame. "indexed" false: never looked up by its transform (a draw without one).
      Object& Push(uint64_t key, Object&& object, bool indexed = true)
      {
         auto& objects = current[key];
         if constexpr (requires { object.run_place; })
         {
            object.run_place = NextRunPlace(objects, object.transform);
         }
         if (indexed)
         {
            current_exact.Add(key, object.transform, objects.size());
         }
         return objects.emplace_back(std::move(object));
      }

      // At frame start: this frame's objects become the previous ones, gone if "previous_valid" is false (frames without a scene came
      // between). Swapped, not rebuilt: the lists keep their nodes and capacity (an empty list matches nothing); keys drawn in neither
      // of the last two frames go.
      void EndFrame(bool previous_valid)
      {
         previous.swap(current);
         previous_exact.entries.swap(current_exact.entries);
         current_exact.entries.clear();
         std::erase_if(current, [](const auto& entry)
            { return entry.second.empty(); });
         for (auto& entry : current)
         {
            entry.second.clear();
         }
         if (!previous_valid)
         {
            previous.clear();
            previous_exact.entries.clear();
         }
         previous_exact.Seal();
      }

      // Forgets this frame's objects so far (a view that restarts the frame)
      void ClearCurrent()
      {
         for (auto& entry : current)
         {
            entry.second.clear();
         }
         current_exact.entries.clear();
      }

      // Frees everything (device teardown, motion vectors off)
      void Reset()
      {
         current.clear();
         previous.clear();
         current_exact = {};
         previous_exact = {};
      }

      // Last frame's object with this key nearest to "transform", see "FindNearest" (by draw order: called before this draw's "Push").
      // It outlives the draw: the previous objects only change at the next "EndFrame".
      template <typename Compatible>
      const Object* FindNearest(uint64_t key, const ObjectTransform& transform, Compatible compatible) const
      {
         const auto candidates = previous.find(key);
         if (candidates == previous.end())
            return nullptr;
         const auto drawn = current.find(key);
         const size_t order = (drawn != current.end() ? drawn->second.size() : 0);
         return PatchedDraws::FindNearest(candidates->second, order, previous_exact, key, transform, compatible);
      }

      // The "run_place" the next "Push" of this key and transform gets. A run is a key's consecutive objects with one transform: the
      // strips of a CPU skinned model drawn with one matrix (RE4), which no transform tells apart.
      uint32_t NextRunPlace(uint64_t key, const ObjectTransform& transform) const
      {
         const auto drawn = current.find(key);
         return (drawn != current.end() ? NextRunPlace(drawn->second, transform) : 0);
      }

      // Last frame's object at "place" in the run of "match" (last frame's object of this key, from "FindNearest", which only finds
      // the run: a moved model's strips all get its first), null if that run was shorter. O(1): a run's places are consecutive.
      const Object* SameRunPlace(uint64_t key, const Object* match, uint32_t place) const
      {
         const auto candidates = previous.find(key);
         if (match == nullptr || candidates == previous.end())
            return nullptr;
         const std::vector<Object>& objects = candidates->second;
         const size_t match_index = size_t(match - objects.data()); // Wraps past the end if "match" is before the list
         if (match_index >= objects.size() || match->run_place > match_index)
            return nullptr;
         const size_t index = match_index - match->run_place + place;
         if (index >= objects.size())
            return nullptr;
         const Object& object = objects[index];
         return (object.transform == match->transform && object.run_place == place ? &object : nullptr);
      }

      const Map& Current() const
      {
         return current;
      }
      const Map& Previous() const
      {
         return previous;
      }

   private:
      static uint32_t NextRunPlace(const std::vector<Object>& objects, const ObjectTransform& transform)
      {
         return (!objects.empty() && objects.back().transform == transform ? objects.back().run_place + 1 : 0);
      }

      Map current;
      Map previous;
      ExactTransformIndex current_exact;
      ExactTransformIndex previous_exact; // Sealed
   };

   // A development check of a frame's motion vector objects by draw key: those with another object's "transform" but other
   // constants. Their previous frame match is arbitrary (a tie-break transform that isn't per object, e.g. bone rows); 0 when the
   // tie-break works. Only objects of one transform hash are compared (thousands of copies of one mesh made it quadratic).
   template <typename Object, typename Hash, typename SameConstants>
   uint32_t CountTieBreakCollisions(const std::unordered_map<uint64_t, std::vector<Object>, Hash>& objects_by_key, SameConstants same_constants)
   {
      uint32_t collisions = 0;
      std::vector<std::pair<uint64_t, uint32_t>> by_hash; // "TransformHash", index
      for (const auto& [key, objects] : objects_by_key)
      {
         by_hash.clear();
         for (size_t i = 0; i < objects.size(); i++)
         {
            by_hash.emplace_back(TransformHash(0, objects[i].transform), uint32_t(i));
         }
         std::sort(by_hash.begin(), by_hash.end());
         for (size_t run_start = 0, run_end = 0; run_start < by_hash.size(); run_start = run_end)
         {
            while (run_end < by_hash.size() && by_hash[run_end].first == by_hash[run_start].first)
            {
               run_end++;
            }
            for (size_t i = run_start; i < run_end; i++)
            {
               const Object& object = objects[by_hash[i].second];
               for (size_t j = run_start; j < run_end; j++)
               {
                  const Object& other = objects[by_hash[j].second];
                  if (i != j && object.transform == other.transform && !same_constants(object, other))
                  {
                     collisions++;
                     break;
                  }
               }
            }
         }
      }
      return collisions;
   }

   // The same count for a "same_constants" that is an equivalence (equal bytes): an object collides exactly when the objects of its
   // transform aren't all the same, so each is compared with the first of its transform only. Linear in the copies of one transform,
   // where the pairwise count is quadratic: RE4's thousands of identity world draws per key took 60 ms a frame.
   template <typename Object, typename Hash, typename SameConstants>
   uint32_t CountTieBreakCollisionsOfEquivalence(const std::unordered_map<uint64_t, std::vector<Object>, Hash>& objects_by_key, SameConstants same_constants)
   {
      uint32_t collisions = 0;
      std::vector<std::pair<uint64_t, uint32_t>> by_hash; // "TransformHash", index
      std::vector<bool> grouped;
      for (const auto& [key, objects] : objects_by_key)
      {
         by_hash.clear();
         for (size_t i = 0; i < objects.size(); i++)
         {
            by_hash.emplace_back(TransformHash(0, objects[i].transform), uint32_t(i));
         }
         std::sort(by_hash.begin(), by_hash.end());
         for (size_t run_start = 0, run_end = 0; run_start < by_hash.size(); run_start = run_end)
         {
            while (run_end < by_hash.size() && by_hash[run_end].first == by_hash[run_start].first)
            {
               run_end++;
            }
            // A hash run holds one transform but for hash collisions: each transform's objects are a group, led by its first
            grouped.assign(run_end - run_start, false);
            for (size_t first = run_start; first < run_end; first++)
            {
               if (grouped[first - run_start])
                  continue;
               const Object& head = objects[by_hash[first].second];
               uint32_t members = 0;
               bool mixed = false;
               for (size_t i = first; i < run_end; i++)
               {
                  const Object& object = objects[by_hash[i].second];
                  if (grouped[i - run_start] || object.transform != head.transform)
                     continue;
                  grouped[i - run_start] = true;
                  members++;
                  mixed |= !same_constants(head, object);
               }
               collisions += (mixed ? members : 0);
            }
         }
      }
      return collisions;
   }

   // Constant copies (shared, null until a buffer's first upload) holding the same bytes, for "CountTieBreakCollisions"
   inline bool SameBytes(const std::shared_ptr<const std::vector<uint8_t>>& a, const std::shared_ptr<const std::vector<uint8_t>>& b)
   {
      return a == b || (a && b && *a == *b);
   }

   // Dual source blending (SRC1 factors) allows RT0 only: a state given more targets fails or loses its blending (Dead Island's
   // fog/lighting combine then dropped the specular buffer). A "create_pipeline" callback adding targets must leave it untouched.
   inline bool IsDualSourceBlend(const reshade::api::blend_desc& desc)
   {
      using reshade::api::blend_factor;
      const auto is_dual_source = [](blend_factor factor)
      {
         return factor == blend_factor::source1_color || factor == blend_factor::one_minus_source1_color || factor == blend_factor::source1_alpha ||
                factor == blend_factor::one_minus_source1_alpha;
      };
      return desc.blend_enable[0] && (is_dual_source(desc.source_color_blend_factor[0]) || is_dual_source(desc.dest_color_blend_factor[0]) ||
                                        is_dual_source(desc.source_alpha_blend_factor[0]) || is_dual_source(desc.dest_alpha_blend_factor[0]));
   }

   // A "create_pipeline" callback giving every blend state Luma's extra targets, so no draw needs its own copy of the game's state
   // (ReShade turns independent blending on only when a target now differs): the motion vector target ("target_slot", bound only by
   // the motion vector draws) unblended and, with a "reactive_slot", FSR's masks (x reactive, y transparency & composition) max
   // blended: the strongest alpha blended draw per pixel (max never exceeds what one wrote).
   // "repair_per_target_blend" (dgVoodoo): it sometimes leaves blending on for a secondary target while RT0 has it off. D3D9 has one
   // global blend state and only per-target write masks (D3DRS_COLORWRITEENABLE1/2/3), so the game never asked for it and that target
   // is corrupted. RT0's blend goes to the game's other targets, their write masks stay (legal per target in D3D9). An unbound
   // target's blend does nothing, so repairing every state equals repairing the bound targets of each draw.
   // "blend_alpha_blended_target": a state alpha blending RT0 (SRC_ALPHA / INV_SRC_ALPHA, add) blends the motion vector target the same
   // way, by the alpha the patched pixel shader writes there ("PatchPixelShaderReactive"'s "motion_vectors"); every draw with such a
   // state and that target bound must then write it.
   template <uint32_t target_slot, uint32_t reactive_slot = UINT32_MAX, bool repair_per_target_blend = false, bool blend_alpha_blended_target = false>
   bool OnCreateBlendState(reshade::api::device* device, reshade::api::pipeline_layout layout, uint32_t subobject_count, const reshade::api::pipeline_subobject* subobjects)
   {
      for (uint32_t i = 0; i < subobject_count; i++)
      {
         if (subobjects[i].type != reshade::api::pipeline_subobject_type::blend_state)
            continue;
         auto& desc = *static_cast<reshade::api::blend_desc*>(subobjects[i].data);
         // Its draws don't get the extra targets bound either
         if (IsDualSourceBlend(desc))
            return false;
         using reshade::api::blend_factor;
         if (repair_per_target_blend && !desc.blend_enable[0])
         {
            for (uint32_t rt = 1; rt < target_slot; rt++)
            {
               if (!desc.blend_enable[rt])
                  continue;
               desc.blend_enable[rt] = false;
               desc.logic_op_enable[rt] = desc.logic_op_enable[0];
               desc.source_color_blend_factor[rt] = desc.source_color_blend_factor[0];
               desc.dest_color_blend_factor[rt] = desc.dest_color_blend_factor[0];
               desc.color_blend_op[rt] = desc.color_blend_op[0];
               desc.source_alpha_blend_factor[rt] = desc.source_alpha_blend_factor[0];
               desc.dest_alpha_blend_factor[rt] = desc.dest_alpha_blend_factor[0];
               desc.alpha_blend_op[rt] = desc.alpha_blend_op[0];
               desc.logic_op[rt] = desc.logic_op[0];
            }
         }
         const bool alpha_blended = blend_alpha_blended_target && desc.blend_enable[0] && desc.source_color_blend_factor[0] == blend_factor::source_alpha &&
                                    desc.dest_color_blend_factor[0] == blend_factor::one_minus_source_alpha && desc.color_blend_op[0] == reshade::api::blend_op::add;
         desc.blend_enable[target_slot] = alpha_blended;
         desc.render_target_write_mask[target_slot] = 0xF;
         if (alpha_blended)
         {
            desc.source_color_blend_factor[target_slot] = desc.source_alpha_blend_factor[target_slot] = blend_factor::source_alpha;
            desc.dest_color_blend_factor[target_slot] = desc.dest_alpha_blend_factor[target_slot] = blend_factor::one_minus_source_alpha;
            desc.color_blend_op[target_slot] = desc.alpha_blend_op[target_slot] = reshade::api::blend_op::add;
         }
         if constexpr (reactive_slot != UINT32_MAX)
         {
            desc.blend_enable[reactive_slot] = true;
            desc.source_color_blend_factor[reactive_slot] = desc.dest_color_blend_factor[reactive_slot] = reshade::api::blend_factor::one;
            desc.source_alpha_blend_factor[reactive_slot] = desc.dest_alpha_blend_factor[reactive_slot] = reshade::api::blend_factor::one;
            desc.color_blend_op[reactive_slot] = desc.alpha_blend_op[reactive_slot] = reshade::api::blend_op::max;
            desc.render_target_write_mask[reactive_slot] = 0x3;
         }
         return true;
      }
      return false;
   }
} // namespace PatchedDraws
