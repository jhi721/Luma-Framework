#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

// Finding last frame's draw of an object, whatever the API
namespace Luma {
namespace Effects {
namespace MotionVectors {
// Pointer and `HashCombine` keys: one multiply spreads them over the buckets (std::hash runs FNV-1a on every byte)
struct KeyHash
{
   size_t operator()(uint64_t key) const noexcept
   {
      return size_t((key * 0x9E3779B97F4A7C15ull) >> 32);
   }
};

// The rows of a matrix product, in double (absolute world translations)
struct Matrix44D
{
   std::array<double, 16> m = {1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 1.0};

   Matrix44D GetTransposed() const;
   // Not finite when singular
   Matrix44D GetInverted() const;
   friend Matrix44D operator*(const Matrix44D& a, const Matrix44D& b);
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
      return MotionVectors::FindNearest(candidates->second, order, previous_exact, key, transform, compatible);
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
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
