#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <unordered_map>
#include <utility>
#include <vector>

#include <d3d11_1.h>
#include <wrl/client.h>

// Game draws redone with patched shaders (the motion vector ones, MotionVectorPatch.hpp): swapping the shaders in and out, uploading
// the extra constants they read, and finding last frame's draw of the same object. The caller is inside a Luma scope.
namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace D3D11 {
using Microsoft::WRL::ComPtr;

// A patched shader left bound after its draw, with the game's shader it replaced
template <typename T>
struct BoundShader
{
   ComPtr<T> patched;
   ComPtr<T> game;
};

// Binds a patched shader and leaves it bound after the draw. If the game hasn't bound another since, the next draw has the same
// original shader: it binds it again (a no-op) or puts the game's back first.
void BindPatchedShader(ID3D11DeviceContext* context, ID3D11VertexShader* patched, BoundShader<ID3D11VertexShader>* bound);
void BindPatchedShader(ID3D11DeviceContext* context, ID3D11PixelShader* patched, BoundShader<ID3D11PixelShader>* bound);
// Puts the game's shader (or its variant) back where a patched one is still bound, before a draw that must not use it
void RestoreGameShader(ID3D11DeviceContext* context, BoundShader<ID3D11VertexShader>* bound);
void RestoreGameShader(ID3D11DeviceContext* context, BoundShader<ID3D11PixelShader>* bound);

// A dynamic constant buffer holding `data`, (re)created at its size; `copy_size` (non zero): only that much of it is written, the
// buffer only grows (uploads of varying size to one slot)
bool WriteDynamicConstants(ID3D11Device* device, ID3D11DeviceContext* context, ComPtr<ID3D11Buffer>& buffer, const void* data, UINT size, UINT copy_size = 0);

// The previous frame's per-draw constants a patched draw reads: in a ring when the device supports constant buffer offsets (one map
// for all of a draw's buffers, no renaming), else in a dynamic buffer per slot, renamed at every upload
struct PreviousConstants
{
   static constexpr UINT RING_SIZE = 4 << 20;
   ComPtr<ID3D11Buffer> ring;
   // The immediate context (not referenced: it lives as long as the device). Only its binds use the ring: a deferred one would get
   // its constant buffers bound on this one, and must DISCARD its first Map of a buffer in each command list.
   ID3D11DeviceContext1* ring_context = nullptr;
   UINT ring_offset = 0;
   bool checked = false;
   std::vector<ComPtr<ID3D11Buffer>> buffers; // Without the ring, one per slot

   // Binds each `slots` pair's previous slot: its upload, or where there is none (null), its current buffer (zero motion).
   // `read_sizes` (optional, 0 = all): the bytes of each upload the shader reads (Dxbc::ConstantBufferBytes), the ring gets only those.
   void Bind(ID3D11Device* device, ID3D11DeviceContext* context, std::span<const std::pair<uint32_t, uint32_t>> slots,
      std::span<const std::vector<uint8_t>* const> uploads, std::span<ID3D11Buffer* const> current, std::span<const UINT> read_sizes = {});
};

// Pointer and `HashCombine` keys: one multiply spreads them over the buckets (std::hash runs FNV-1a on every byte)
struct KeyHash
{
   size_t operator()(uint64_t key) const noexcept
   {
      return size_t((key * 0x9E3779B97F4A7C15ull) >> 32);
   }
};

// CPU copies of the constant buffers the patched draws read their object and camera from (dgVoodoo's vc4), by buffer: a draw
// registers its buffer (`Register`, empty until its first upload), the buffer hooks copy every upload (a Map(WRITE_DISCARD) at its
// Unmap, an UpdateSubresource), and a draw's constants are its buffer's latest upload (`Snapshot`). Unlocked: the buffer hooks and
// the draws are all calls on the immediate context, which D3D11 requires its caller to serialize (dgVoodoo has no deferred
// contexts); only `Restart` and `MayBeRegistered` may come from another thread.
struct ObjectConstants
{
   using Copy = std::shared_ptr<const std::vector<uint8_t>>;

   struct Entry
   {
      // The last upload, rewritten in place: dgVoodoo maps a vc4 buffer for most draws, patched ones or not
      std::vector<uint8_t> latest;
      Copy copy; // `latest` whole, for the draws since that upload reading all of it (skinned: shared; made by the first)
      Copy trimmed_copy; // The same for the last trimmed size asked: a game's draws mostly outnumber its uploads
      void* mapped = nullptr; // The real pointer of a Map redirected to `latest`, until its Unmap
      UINT size = 0; // The buffer's
      uint32_t generation = 0; // `generation` at the upload: an older one predates a pause of the hooks
   };

   std::unordered_map<uint64_t, Entry, KeyHash> entries;
   // Raised when the hooks restart (`Restart`): the uploads they missed make every older `latest` stale. A counter rather than
   // emptying the entries, which the frame's thread owns (dgVoodoo may present from another thread).
   std::atomic<uint32_t> generation = 1;
   uint32_t open_maps = 0; // Maps redirected to `latest` and not unmapped yet: most Unmaps skip the lookup
   // The first registered buffers and their entries (a node's address stays while the map grows), so a buffer hook finds them
   // without a lookup. With more registered, every buffer takes the map lookup. The handles are read lock free
   // (`MayBeRegistered`); an unregistered buffer's slot holds `FREE_SLOT` until the next registration takes it.
   static constexpr uint32_t MAX_FILTERED = 32;
   static constexpr uint64_t FREE_SLOT = 1; // Never a handle
   std::array<std::atomic<uint64_t>, MAX_FILTERED> filtered_handles = {};
   std::array<Entry*, MAX_FILTERED> filtered_entries = {};
   std::atomic<uint32_t> filtered_count = 0;
   std::atomic<bool> filter_overflow = false;
   // Every pooled copy, and by size those nobody held anymore at the last `TrimPool` (taken by the next copies of that size)
   std::vector<std::shared_ptr<std::vector<uint8_t>>> pool;
   std::unordered_map<size_t, std::vector<uint32_t>> pool_free;
   size_t made = 0; // Copies asked for since the last `TrimPool`

   // False if the buffer surely isn't registered. Lock free, from any thread: a game's buffer hooks skip the game's other buffers
   // before taking its lock.
   bool MayBeRegistered(uint64_t handle) const;

   // The registered buffer's entry, null if the buffer isn't one
   Entry* Find(uint64_t handle);

   // The buffer's entry, registered (and filtered while there is room) on its first draw
   Entry& Register(ID3D11Buffer* buffer);

   // A destroyed buffer leaves the entries and the filter (its address can come back as another buffer, of another size); the
   // copies the draws took stay theirs
   void Unregister(uint64_t handle);

   // The entry's last upload, null if there was none since the last `Restart`
   const std::vector<uint8_t>* Latest(const Entry& entry) const;

   // A copy of `size` bytes from `bytes`: one nobody held anymore at the last `TrimPool`, else a new one
   Copy NewCopy(const uint8_t* bytes, size_t size);

   // What a draw keeps of its buffer's latest upload: the bytes its vertex shader reads (`read_size`, Dxbc::ConstantBufferBytes;
   // at least `min_size`; 0: all), a copy of its own, or the entry's one copy for the draws reading all of it. Null without an
   // upload since the last `Restart`.
   Copy Snapshot(Entry& entry, size_t read_size = 0, size_t min_size = 0);

   // After the Map: a registered buffer mapped for a whole rewrite is written to its `latest` instead until its Unmap (`mapped`'s
   // pointer). A mapped pointer must not be read back: AMD's is write-combined, a 4 KB copy took 28 us per draw there. A
   // partial or appending write (the copies would miss it) leaves the entry's `mapped` null. Null if the buffer isn't registered.
   Entry* OnMap(uint64_t handle, D3D11_MAP type, D3D11_MAPPED_SUBRESOURCE& mapped);

   // Before the Unmap: a redirected Map's write reaches the buffer. True if there was one. Must run even with motion vectors just
   // turned off (the game wrote only to `latest`), so hooks don't gate it on that.
   bool OnUnmap(uint64_t handle);

   // Before the UpdateSubresource: a partial update is merged into the last upload, else into zeros. True if copied.
   bool OnUpdate(uint64_t handle, const void* data, uint64_t offset, uint64_t size);

   // The hooks restart after a pause (motion vectors off, the hooks unregistered): every upload so far is stale. Any thread.
   void Restart();

   // At present: the pooled copies only the pool holds (superseded, no object or camera keeps them) are free for the next ones, as
   // many as were asked for since the last call (`active`, else none): frames without a scene (loading, videos, menus) would keep
   // their peak otherwise
   void TrimPool(bool active);

   void ReleasePool();

   // Frees the uploads (the buffers stay registered and filtered, their draws uncopied until the next upload). Only from the thread
   // of the buffer hooks.
   void ReleaseUploads();
};

// The immediate context's blend and depth stencil states, the vertex shader's per-draw constant buffer, vertex buffer 0
// and the index buffer as the game last bound them (the bind events), so the draws don't query them (an AddRef and a
// Release each, several per draw). Not referenced: an object lives while bound. Luma's own passes put the game's back.
struct BoundStates
{
   ID3D11BlendState* blend_state = nullptr;
   ID3D11DepthStencilState* depth_stencil_state = nullptr;
   ID3D11Buffer* object_buffer = nullptr;
   ID3D11Buffer* vertex_buffer = nullptr;
   UINT vertex_offset = 0;
   UINT vertex_stride = 0;
   ID3D11Buffer* index_buffer = nullptr;
   UINT index_offset = 0;
   // The patched draws' jitter buffer is still bound at its slot (a game bind over it resets it)
   bool jitter_bound = false;
   // The same for the last previous constants: a draw with the same ones skips their upload
   bool previous_bound = false;
   // DepthTested's last state and its result (see ResetDepthTest)
   ID3D11DepthStencilState* depth_test_state = nullptr;
   bool depth_test = true;
   bool stencil_test = false;
   bool depth_write = true;

   // The bound depth stencil state tests depth (meshes do; full screen passes and composites don't), cached by state
   bool DepthTested();
   bool StencilTested();
   bool DepthWritten();
   // Forgets DepthTested's cached state (when the scene opens: a released state's address comes back for another)
   void ResetDepthTest();
};

// An object's world transform, the tie-break between the motion vector draws sharing a draw key (props): its axes and translation
// (3x4). The translation alone ties for modular pieces that share a pivot and differ only by rotation (BL2's arches).
using ObjectTransform = std::array<float, 12>;

// A row vector matrix's (UE3's LocalToWorld) first three rows' xyz and its translation row's, from its first row
ObjectTransform ReadRowVectorTransform(const uint8_t* first_row);
// Squared distance between two objects' transforms: the nearest is the same object a frame earlier
float TransformDistance(const ObjectTransform& a, const ObjectTransform& b);
// A draw key and an exact transform, mixed into the key's hash: equal transforms (operator==) hash equally, -0 as 0 (a denormal
// equal to 0 under DAZ doesn't: its lookup misses and the scan finds it). 32 bit FNV-1a (a 64 bit multiply is a call on x86) in
// four independent lanes in registers, folded at the end: one chain of 12 dependent multiplies with a float compare each cost RE4
// 0.2 ms a frame (13k draws).
uint64_t TransformHash(uint64_t key, const ObjectTransform& transform);

// A frame's motion vector objects by draw key and exact transform, for `FindNearest`: the same object a frame later is nearly
// always at distance 0, found here without scanning its key's candidates. That scan is quadratic in the copies of one mesh: TW2's
// foliage with a long view distance (thousands of one tree) fell to 4 fps. Filled as the frame draws (`Add`, the object's index
// in its key's list), hashed once it's last frame's (`Seal`, deferred to the first `Find`: a frame whose draws all match by their
// draw order never builds the table). Reused: no allocation once grown.
struct ExactTransformIndex
{
   std::vector<std::pair<uint64_t, uint32_t>> entries; // `TransformHash`, index; as drawn
   // Open addressing over `entries` (entry + 1, 0: free), built on demand by the const `Find` (one thread: the draws'). A table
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
   // `FindNearest`'s scan picks at distance 0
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

// The candidate (an object of last frame with the same draw key) nearest to `transform` among those `compatible` accepts (same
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

// The same, with last frame's `exact` index of the candidates (sealed): the scan only runs for objects not drawn last frame with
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

// The same, trying first the candidates drawn at this draw's place in its key's order (`order`: the key's draws before it this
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
   // Short lists scan, as fast as the index without its sort
   constexpr size_t SCAN_LIMIT = 32;
   if (candidates.size() <= SCAN_LIMIT)
      return FindNearest(candidates, transform, compatible);
   return FindNearest(candidates, exact, key, transform, compatible);
}

// A game's motion vector objects (each with a `transform`) by draw key, this frame's and last frame's, with their exact transform
// indices kept in step: the lists and the indices only change together here, so no draw falls back to the quadratic scan.
template <typename Object, typename Hash = std::hash<uint64_t>>
class FrameObjects
{
public:
   using Map = std::unordered_map<uint64_t, std::vector<Object>, Hash>;

   // Kept as drawn for the next frame. `indexed` false: never looked up by its transform (a draw without one).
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

   // At frame start: this frame's objects become the previous ones, gone if `previous_valid` is false (frames without a scene came
   // between). Swapped, not rebuilt: the lists keep their nodes and capacity (an empty list matches nothing); keys drawn in neither
   // of the last two frames go.
   void EndFrame(bool previous_valid)
   {
      previous.swap(current);
      previous_exact.entries.swap(current_exact.entries);
      current_exact.entries.clear();
      std::erase_if(current, [](const auto& entry) { return entry.second.empty(); });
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

   // Last frame's object with this key nearest to `transform`, see `FindNearest` (by draw order: called before this draw's `Push`).
   // It outlives the draw: the previous objects only change at the next `EndFrame`.
   template <typename Compatible>
   const Object* FindNearest(uint64_t key, const ObjectTransform& transform, Compatible compatible) const
   {
      const auto candidates = previous.find(key);
      if (candidates == previous.end())
         return nullptr;
      const auto drawn = current.find(key);
      const size_t order = (drawn != current.end() ? drawn->second.size() : 0);
      return D3D11::FindNearest(candidates->second, order, previous_exact, key, transform, compatible);
   }

   // The `run_place` the next `Push` of this key and transform gets. A run is a key's consecutive objects with one transform: the
   // strips of a CPU skinned model drawn with one matrix (RE4), which no transform tells apart.
   uint32_t NextRunPlace(uint64_t key, const ObjectTransform& transform) const
   {
      const auto drawn = current.find(key);
      return (drawn != current.end() ? NextRunPlace(drawn->second, transform) : 0);
   }

   // Last frame's object at `place` in the run of `match` (last frame's object of this key, from `FindNearest`, which only finds
   // the run: a moved model's strips all get its first), null if that run was shorter. O(1): a run's places are consecutive.
   const Object* SameRunPlace(uint64_t key, const Object* match, uint32_t place) const
   {
      const auto candidates = previous.find(key);
      if (match == nullptr || candidates == previous.end())
         return nullptr;
      const std::vector<Object>& objects = candidates->second;
      const size_t match_index = size_t(match - objects.data()); // Wraps past the end if `match` is before the list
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

// A development check of a frame's motion vector objects by draw key: those with another object's `transform` but other
// constants. Their previous frame match is arbitrary (a tie-break transform that isn't per object, e.g. bone rows); 0 when the
// tie-break works. `same_constants` is an equivalence (equal bytes): an object collides exactly when the objects of its transform
// aren't all the same, so each is compared with the first of its transform only (every pair took RE4 60 ms a frame).
template <typename Object, typename Hash, typename SameConstants>
uint32_t CountTieBreakCollisions(const std::unordered_map<uint64_t, std::vector<Object>, Hash>& objects_by_key, SameConstants same_constants)
{
   uint32_t collisions = 0;
   std::vector<std::pair<uint64_t, uint32_t>> by_hash; // `TransformHash`, index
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

struct BlendStateOptions
{
   // Bound only by the motion vector draws, unblended. UINT32_MAX: none.
   uint32_t target_slot = 0;
   // FSR's masks (x reactive, y transparency & composition), max blended: the strongest alpha blended draw per pixel (max never
   // exceeds what one wrote). UINT32_MAX: none.
   uint32_t reactive_slot = UINT32_MAX;
   // dgVoodoo sometimes leaves blending on for a secondary target while RT0 has it off. D3D9 has one global blend state and only
   // per-target write masks (D3DRS_COLORWRITEENABLE1/2/3), so the game never asked for it and that target is corrupted. RT0's blend
   // goes to the game's other targets, their write masks stay (legal per target in D3D9). An unbound target's blend does nothing, so
   // repairing every state equals repairing the bound targets of each draw.
   bool repair_per_target_blend = false;
   // A state alpha blending RT0 (SRC_ALPHA / INV_SRC_ALPHA, add) blends the motion vector target the same way, by the alpha the
   // patched pixel shader writes there (Patch::ReactiveMode::AlphaMotionVectors); every draw with such a state and that target bound
   // must then write it.
   bool blend_alpha_blended_target = false;
};

// For on_create_blend_state: gives a blend state Luma's extra targets, so no draw needs its own copy of the game's state. False,
// untouched, for dual source blending (SRC1 factors), which allows RT0 only: a state given more targets fails or loses its blending
// (Dead Island's fog/lighting combine then dropped the specular buffer); and for logic operations, which rule out independent blending.
bool AddTargetsToBlendState(D3D11_BLEND_DESC1& desc, const BlendStateOptions& options);
} // namespace D3D11
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
