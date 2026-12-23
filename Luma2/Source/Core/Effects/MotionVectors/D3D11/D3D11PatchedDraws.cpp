#include "Effects/MotionVectors/D3D11/D3D11PatchedDraws.hpp"

#include <cassert>

#include "Log/Log.hpp"

namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace D3D11 {
namespace {
void GetShader(ID3D11DeviceContext* context, ID3D11VertexShader** shader) { context->VSGetShader(shader, nullptr, nullptr); }

void GetShader(ID3D11DeviceContext* context, ID3D11PixelShader** shader) { context->PSGetShader(shader, nullptr, nullptr); }

void SetShader(ID3D11DeviceContext* context, ID3D11VertexShader* shader) { context->VSSetShader(shader, nullptr, 0); }

void SetShader(ID3D11DeviceContext* context, ID3D11PixelShader* shader) { context->PSSetShader(shader, nullptr, 0); }

template <typename T>
void BindPatched(ID3D11DeviceContext* context, T* patched, BoundShader<T>* bound)
{
   ComPtr<T> current;
   GetShader(context, &current);
   if (current.Get() == patched)
      return;
   // Over the last patched shader: the game's one under it stays the one to put back
   if (!bound->patched || current != bound->patched)
      bound->game = std::move(current);
   bound->patched = patched;
   SetShader(context, patched);
}

template <typename T>
void RestoreGame(ID3D11DeviceContext* context, BoundShader<T>* bound)
{
   if (!bound->patched)
      return;
   ComPtr<T> current;
   GetShader(context, &current);
   if (current == bound->patched)
      SetShader(context, bound->game.Get());
   *bound = {};
}

bool IsDualSource(D3D11_BLEND factor)
{
   return factor == D3D11_BLEND_SRC1_COLOR || factor == D3D11_BLEND_INV_SRC1_COLOR || factor == D3D11_BLEND_SRC1_ALPHA || factor == D3D11_BLEND_INV_SRC1_ALPHA;
}
} // namespace

void BindPatchedShader(ID3D11DeviceContext* context, ID3D11VertexShader* patched, BoundShader<ID3D11VertexShader>* bound) { BindPatched(context, patched, bound); }

void BindPatchedShader(ID3D11DeviceContext* context, ID3D11PixelShader* patched, BoundShader<ID3D11PixelShader>* bound) { BindPatched(context, patched, bound); }

void RestoreGameShader(ID3D11DeviceContext* context, BoundShader<ID3D11VertexShader>* bound) { RestoreGame(context, bound); }

void RestoreGameShader(ID3D11DeviceContext* context, BoundShader<ID3D11PixelShader>* bound) { RestoreGame(context, bound); }

bool WriteDynamicConstants(ID3D11Device* device, ID3D11DeviceContext* context, ComPtr<ID3D11Buffer>& buffer, const void* data, UINT size, UINT copy_size)
{
   D3D11_BUFFER_DESC desc = {};
   if (buffer)
      buffer->GetDesc(&desc);
   // A trimmed upload (`copy_size`) reuses any buffer big enough
   if (desc.ByteWidth < size || (copy_size == 0 && desc.ByteWidth != size))
   {
      buffer.Reset();
      desc = {size, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
      device->CreateBuffer(&desc, nullptr, &buffer);
   }
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (!buffer || FAILED(context->Map(buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return false;
   std::memcpy(mapped.pData, data, copy_size == 0 ? size : copy_size);
   context->Unmap(buffer.Get(), 0);
   return true;
}

void PreviousConstants::Bind(ID3D11Device* device, ID3D11DeviceContext* context, std::span<const std::pair<uint32_t, uint32_t>> slots,
   std::span<const std::vector<uint8_t>* const> uploads, std::span<ID3D11Buffer* const> current, std::span<const UINT> read_sizes)
{
   if (context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && !std::exchange(checked, true))
   {
      D3D11_FEATURE_DATA_D3D11_OPTIONS options = {};
      ComPtr<ID3D11DeviceContext1> context1;
      const D3D11_BUFFER_DESC desc = {RING_SIZE, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE};
      if (SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options))) && options.ConstantBufferOffsetting &&
         options.MapNoOverwriteOnDynamicConstantBuffer && SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(&context1))) &&
         SUCCEEDED(device->CreateBuffer(&desc, nullptr, &ring)))
      {
         ring_context = context1.Get();
         ring_offset = RING_SIZE; // The first write discards
      }
      Log::Info("Motion vectors: previous constants {}", ring ? "in a ring (constant buffer offsets)" : "in renamed buffers (no constant buffer offsets)");
   }

   constexpr size_t MAX_SLOTS = 8;
   const size_t count = (std::min)(slots.size(), MAX_SLOTS);
   assert(slots.size() <= MAX_SLOTS && uploads.size() >= count && current.size() >= count);
   ID3D11Buffer* buffers_to_bind[MAX_SLOTS];
   UINT bytes[MAX_SLOTS] = {}, sizes[MAX_SLOTS] = {};
   UINT total = 0;
   for (size_t i = 0; i < count; i++)
   {
      buffers_to_bind[i] = current[i];
      if (!uploads[i])
         continue;
      bytes[i] = UINT(uploads[i]->size());
      if (i < read_sizes.size() && read_sizes[i] != 0)
         bytes[i] = (std::min)(bytes[i], read_sizes[i]);
      // `FirstConstant` and `NumConstants` are multiples of 16 constants (256 bytes)
      total += sizes[i] = (bytes[i] + 255u) & ~255u;
   }
   if (ring && context == ring_context && total != 0 && total <= RING_SIZE)
   {
      const bool restart = ring_offset + total > RING_SIZE;
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (SUCCEEDED(context->Map(ring.Get(), 0, restart ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0, &mapped)))
      {
         UINT offset = restart ? 0u : ring_offset;
         UINT first_constants[MAX_SLOTS], constant_counts[MAX_SLOTS];
         for (size_t i = 0; i < count; i++)
         {
            if (!uploads[i])
               continue;
            std::memcpy(static_cast<uint8_t*>(mapped.pData) + offset, uploads[i]->data(), bytes[i]);
            first_constants[i] = offset / 16;
            constant_counts[i] = sizes[i] / 16;
            offset += sizes[i];
         }
         context->Unmap(ring.Get(), 0);
         ring_offset = offset;
         ID3D11Buffer* const ring_buffer = ring.Get();
         for (size_t i = 0; i < count; i++)
         {
            if (uploads[i])
               ring_context->VSSetConstantBuffers1(slots[i].second, 1, &ring_buffer, &first_constants[i], &constant_counts[i]);
            else
               context->VSSetConstantBuffers(slots[i].second, 1, &buffers_to_bind[i]);
         }
         return;
      }
   }
   // Uploads of one slot vary in size (a whole copy, a trimmed one): its buffer only grows, and takes only what the shader reads
   buffers.resize(count);
   for (size_t i = 0; i < count; i++)
   {
      if (uploads[i] && bytes[i] != 0 && WriteDynamicConstants(device, context, buffers[i], uploads[i]->data(), sizes[i], bytes[i]))
      {
         buffers_to_bind[i] = buffers[i].Get();
      }
      context->VSSetConstantBuffers(slots[i].second, 1, &buffers_to_bind[i]);
   }
}

bool ObjectConstants::MayBeRegistered(uint64_t handle) const
{
   if (filter_overflow.load(std::memory_order_acquire))
      return true;
   const uint32_t count = filtered_count.load(std::memory_order_acquire);
   for (uint32_t i = 0; i < count; i++)
   {
      if (filtered_handles[i].load(std::memory_order_acquire) == handle)
         return true;
   }
   return false;
}

ObjectConstants::Entry* ObjectConstants::Find(uint64_t handle)
{
   if (!filter_overflow.load(std::memory_order_relaxed))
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

ObjectConstants::Entry& ObjectConstants::Register(ID3D11Buffer* buffer)
{
   const uint64_t handle = reinterpret_cast<uint64_t>(buffer);
   Entry* entry = Find(handle);
   if (entry)
      return *entry;
   entry = &entries[handle];
   D3D11_BUFFER_DESC desc;
   buffer->GetDesc(&desc);
   entry->size = desc.ByteWidth;
   // An unregistered buffer's slot, else the next one (the entry before the handle, which `Find` reads first)
   const uint32_t count = filtered_count.load(std::memory_order_relaxed);
   uint32_t slot = 0;
   while (slot < count && filtered_handles[slot].load(std::memory_order_relaxed) != FREE_SLOT)
      slot++;
   if (slot < MAX_FILTERED)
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

void ObjectConstants::Unregister(uint64_t handle)
{
   const auto it = entries.find(handle);
   if (it == entries.end())
      return;
   if (it->second.mapped)
      open_maps--;
   entries.erase(it);
   const uint32_t count = filtered_count.load(std::memory_order_relaxed);
   for (uint32_t i = 0; i < count; i++)
   {
      if (filtered_handles[i].load(std::memory_order_relaxed) == handle)
      {
         filtered_handles[i].store(FREE_SLOT, std::memory_order_release);
         break;
      }
   }
}

const std::vector<uint8_t>* ObjectConstants::Latest(const Entry& entry) const
{
   return (entry.generation == generation ? &entry.latest : nullptr);
}

ObjectConstants::Copy ObjectConstants::NewCopy(const uint8_t* bytes, size_t size)
{
   made++;
   if (const auto free_copies = pool_free.find(size); free_copies != pool_free.end() && !free_copies->second.empty())
   {
      auto copy = pool[free_copies->second.back()];
      free_copies->second.pop_back();
      std::memcpy(copy->data(), bytes, size);
      return copy;
   }
   auto copy = std::make_shared<std::vector<uint8_t>>(bytes, bytes + size);
   pool.push_back(copy);
   return copy;
}

ObjectConstants::Copy ObjectConstants::Snapshot(Entry& entry, size_t read_size, size_t min_size)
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

ObjectConstants::Entry* ObjectConstants::OnMap(uint64_t handle, D3D11_MAP type, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   Entry* const entry = Find(handle);
   if (!entry)
      return nullptr;
   // Still open: a buffer the game destroyed or never unmapped
   if (std::exchange(entry->mapped, nullptr))
      open_maps--;
   if (type == D3D11_MAP_WRITE_DISCARD)
   {
      // Resized, not cleared: whatever the game leaves unwritten keeps the last upload
      entry->latest.resize(entry->size);
      entry->mapped = std::exchange(mapped.pData, entry->latest.data());
      open_maps++;
   }
   return entry;
}

bool ObjectConstants::OnUnmap(uint64_t handle)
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

bool ObjectConstants::OnUpdate(uint64_t handle, const void* data, uint64_t offset, uint64_t size)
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

void ObjectConstants::Restart()
{
   generation++;
}

void ObjectConstants::TrimPool(bool active)
{
   size_t kept_free = (active ? std::exchange(made, 0) : 0);
   std::erase_if(pool, [&](const auto& copy) {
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

void ObjectConstants::ReleasePool()
{
   pool.clear();
   pool_free.clear();
}

void ObjectConstants::ReleaseUploads()
{
   for (auto& [buffer, entry] : entries)
   {
      entry.copy.reset();
      entry.trimmed_copy.reset();
      // The game is still writing to it, until its Unmap
      if (entry.mapped)
         continue;
      std::vector<uint8_t>().swap(entry.latest);
      entry.generation = 0;
   }
}

bool BoundStates::DepthTested()
{
   if (depth_stencil_state != depth_test_state)
   {
      D3D11_DEPTH_STENCIL_DESC desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
      if (depth_stencil_state)
         depth_stencil_state->GetDesc(&desc);
      depth_test = desc.DepthEnable;
      stencil_test = desc.StencilEnable;
      depth_write = desc.DepthEnable && desc.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL;
      depth_test_state = depth_stencil_state;
   }
   return depth_test;
}

bool BoundStates::StencilTested()
{
   DepthTested();
   return stencil_test;
}

bool BoundStates::DepthWritten()
{
   DepthTested();
   return depth_write;
}

void BoundStates::ResetDepthTest()
{
   depth_test_state = nullptr;
   depth_test = true;
   stencil_test = false;
   depth_write = true;
}

ObjectTransform ReadRowVectorTransform(const uint8_t* first_row)
{
   ObjectTransform transform;
   for (size_t row = 0; row < 4; row++)
   {
      std::memcpy(transform.data() + row * 3, first_row + row * 16, 3 * sizeof(float));
   }
   return transform;
}

float TransformDistance(const ObjectTransform& a, const ObjectTransform& b)
{
   float distance = 0.f;
   for (size_t i = 0; i < a.size(); i++)
   {
      distance += (a[i] - b[i]) * (a[i] - b[i]);
   }
   return distance;
}

uint64_t TransformHash(uint64_t key, const ObjectTransform& transform)
{
   constexpr uint32_t FNV_OFFSET = 2166136261u;
   constexpr uint32_t FNV_PRIME = 16777619u;
   static_assert(std::tuple_size_v<ObjectTransform> % 4 == 0);
   const auto bits = [&transform](size_t i) {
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

bool AddTargetsToBlendState(D3D11_BLEND_DESC1& desc, const BlendStateOptions& options)
{
   const D3D11_RENDER_TARGET_BLEND_DESC1 rt0 = desc.RenderTarget[0];
   const bool dual_source = rt0.BlendEnable && (IsDualSource(rt0.SrcBlend) || IsDualSource(rt0.DestBlend) || IsDualSource(rt0.SrcBlendAlpha) || IsDualSource(rt0.DestBlendAlpha));
   if (dual_source || rt0.LogicOpEnable)
      return false;
   if (!desc.IndependentBlendEnable)
   {
      // Only RT0 was read so far, for every target
      std::ranges::fill(desc.RenderTarget, rt0);
      desc.IndependentBlendEnable = TRUE;
   }
   if (options.repair_per_target_blend && !rt0.BlendEnable)
   {
      for (uint32_t slot = 1; slot < (std::min)({options.target_slot, options.reactive_slot, uint32_t(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT)}); slot++)
      {
         D3D11_RENDER_TARGET_BLEND_DESC1& target = desc.RenderTarget[slot];
         if (!target.BlendEnable)
            continue;
         const UINT8 write_mask = target.RenderTargetWriteMask;
         target = rt0;
         target.RenderTargetWriteMask = write_mask;
      }
   }
   if (options.target_slot != UINT32_MAX)
   {
      D3D11_RENDER_TARGET_BLEND_DESC1& motion_vectors = desc.RenderTarget[options.target_slot];
      motion_vectors = {FALSE, FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_LOGIC_OP_NOOP, D3D11_COLOR_WRITE_ENABLE_ALL};
      if (options.blend_alpha_blended_target && rt0.BlendEnable && rt0.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && rt0.BlendOp == D3D11_BLEND_OP_ADD)
      {
         motion_vectors.BlendEnable = TRUE;
         motion_vectors.SrcBlend = motion_vectors.SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
         motion_vectors.DestBlend = motion_vectors.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
      }
   }
   if (options.reactive_slot != UINT32_MAX)
   {
      desc.RenderTarget[options.reactive_slot] = {TRUE, FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MAX, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_MAX, D3D11_LOGIC_OP_NOOP,
         D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN};
   }
   return true;
}
} // namespace D3D11
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
