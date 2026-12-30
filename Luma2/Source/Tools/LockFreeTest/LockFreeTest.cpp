// What the hooks' hot paths read without a lock (Seqlock, LookupCache, HeapTable, DescriptorArray, StripedCounter, the cached object states), while other threads change it.
// Usage: LockFreeTest.exe. Exit code: the failures.

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <thread>
#include <vector>

#include <Windows.h>

#include "Common/LookupCache.hpp"
#include "Common/Seqlock.hpp"
#include "Common/StripedCounter.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/D3D12/D3D12HeapTable.hpp"

using namespace Luma;
namespace Lifetime = Hooks::Lifetime;

namespace {
constexpr uint32_t THREADS = 4;
int failures = 0;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

// `work(index)` on THREADS threads at once
template <typename Work>
void RunThreads(Work&& work)
{
   std::atomic<uint32_t> waiting = THREADS;
   std::vector<std::jthread> threads;
   for (uint32_t i = 0; i < THREADS; i++)
   {
      threads.emplace_back([&, i] {
         waiting--;
         while (waiting != 0)
            YieldProcessor();
         work(i);
      });
   }
}

// As large as a descriptor
struct Value
{
   std::array<uint64_t, 12> words = {};

   bool IsWhole() const
   {
      return std::ranges::all_of(words, [&](uint64_t word) { return word == words[0]; });
   }
};

Value MakeValue(uint64_t number)
{
   Value value;
   value.words.fill(number);
   return value;
}

void TestSeqlock()
{
   constexpr uint64_t WRITES = 2'000'000;
   {
      Seqlock<Value> shared;
      std::atomic<bool> torn = false, went_back = false;
      RunThreads([&](uint32_t thread) {
         if (thread == 0)
         {
            for (uint64_t i = 1; i <= WRITES; i++)
               shared.StoreAlone(MakeValue(i));
            return;
         }
         for (uint64_t last = 0; last < WRITES;)
         {
            const Value value = shared.Load();
            torn = torn || !value.IsWhole();
            went_back = went_back || value.words[0] < last;
            if (torn || went_back)
               return;
            last = value.words[0];
         }
      });
      Check(!torn, "Seqlock: a reader gets one write's value, with StoreAlone");
      Check(!went_back, "Seqlock: a reader doesn't get an older value after a newer one");
   }
   {
      constexpr uint64_t UPDATES = 200'000;
      Seqlock<Value> shared;
      std::atomic<bool> torn = false;
      RunThreads([&](uint32_t) {
         for (uint64_t i = 0; i < UPDATES; i++)
         {
            shared.Update([](Value& value) { value = MakeValue(value.words[0] + 1); });
            if (!shared.Load().IsWhole())
               torn = true;
         }
      });
      Check(!torn, "Seqlock: a reader gets one write's value, with several writers");
      Check(shared.Load().words[0] == UPDATES * THREADS, "Seqlock: no update is lost");
   }
   {
      // Not allowed, but a game that does must not hang: Load would wait for an odd version for good
      bool works = true;
      for (uint32_t round = 0; round < 500; round++)
      {
         Seqlock<Value> shared;
         RunThreads([&](uint32_t thread) {
            for (uint64_t i = 0; i < 1'000; i++)
               shared.StoreAlone(MakeValue(thread));
         });
         shared.StoreAlone(MakeValue(7));
         works = works && shared.Load().words[0] == 7;
      }
      Check(works, "Seqlock: it still works after StoreAlone on several threads");
   }
}

void TestLookupCache()
{
   constexpr uint64_t KEYS = 8; // Of each thread, more than the cache has room for
   std::shared_mutex mutex;
   std::map<uint64_t, uint64_t> map;
   std::atomic<uint64_t> version = 1;
   std::atomic<uint32_t> misses = 0;
   const auto find = [&](uint64_t key) {
      thread_local LookupCache<uint64_t, 4> cache;
      if (const uint64_t* known = cache.Find(key, version))
         return *known;
      misses++;
      std::shared_lock lock(mutex);
      const auto it = map.find(key);
      return cache.Keep(key, version, it != map.end() ? it->second : 0);
   };
   std::atomic<bool> right = true;
   RunThreads([&](uint32_t thread) {
      for (uint64_t i = 1; i <= 50'000; i++)
      {
         const uint64_t key = 0x1000 + (i % KEYS * THREADS + thread) * 32;
         {
            std::unique_lock lock(mutex);
            if (i % 3 == 0)
               map.erase(key);
            else
               map[key] = i;
            version.fetch_add(1, std::memory_order_release);
         }
         const uint64_t expected = i % 3 == 0 ? 0 : i;
         if (find(key) != expected || find(key) != expected)
            right = false;
      }
   });
   Check(right, "LookupCache: what the map has now, also after an erase");
   bool own = true;
   for (uint32_t round = 0; round < 2; round++)
   {
      for (const auto& [key, value] : map)
         own = own && find(key) == value;
   }
   Check(own, "LookupCache: each key's own value while the map stays the same");
   misses = 0;
   for (uint32_t i = 0; i < 100; i++)
      find(5);
   Check(misses == 1, "LookupCache: the map is asked once while it stays the same");
}

struct Heap
{
   uint64_t start = 0;
};

void TestHeapTable()
{
   constexpr uint64_t SIZE = 0x1000, KEPT = 0x100000, CHANGED = 0x200000;
   Resources::HeapTable<Heap> table;
   for (uint64_t i = 0; i < 8; i++)
      table.Add(KEPT + i * SIZE, KEPT + (i + 1) * SIZE, std::make_shared<Heap>(KEPT + i * SIZE));
   Check(!table.Find(KEPT - 1) && !table.Find(KEPT + 8 * SIZE), "HeapTable: nothing outside of the ranges");
   std::atomic<bool> stops = false, lost = false, stale = false;
   RunThreads([&](uint32_t thread) {
      if (thread != 0)
      {
         for (uint64_t i = 0; !stops; i++)
         {
            const uint64_t start = KEPT + i % 8 * SIZE;
            const Heap* heap = table.Find(start + i % SIZE);
            if (!heap || heap->start != start)
               lost = true;
         }
         return;
      }
      for (uint32_t i = 0; i < 100'000; i++)
      {
         // At the handles of the last one, as the drivers do
         const auto heap = std::make_shared<Heap>(CHANGED);
         table.Add(CHANGED, CHANGED + SIZE, heap);
         // Twice, and in half of the rounds a third time: the list a thread keeps is copied at the second lookup
         for (uint32_t j = 0; j < 2 + i % 2; j++)
            stale = stale || table.Find(CHANGED + 5) != heap.get();
         table.Remove(heap.get());
         for (uint32_t j = 0; j < 2 + i % 2; j++)
            stale = stale || table.Find(CHANGED + 5) != nullptr;
      }
      stops = true;
   });
   Check(!lost, "HeapTable: a heap is found while others come and go");
   Check(!stale, "HeapTable: a heap is found right after it's added, and not after it's removed");
}

void TestHeldHeap()
{
   static bool destroyed = false; // The thread may hold the heap until its next lookup
   Resources::HeapTable<Heap> table;
   std::shared_ptr<Heap> heap(new Heap{0x1000}, [](Heap* released) {
      destroyed = true;
      delete released;
   });
   table.Add(0x1000, 0x2000, heap);
   const bool found = table.Find(0x1000) == heap.get(); // The first lookup after a change
   // As another thread that destroys the heap
   table.Remove(heap.get());
   heap.reset();
   Check(found && !destroyed, "HeapTable: a heap found lives until the thread's next lookup");
   table.Find(0x1000);
   Check(destroyed, "HeapTable: and no longer");
}

void TestDescriptorArray()
{
   constexpr uint32_t COUNT = 5000; // The last chunk isn't whole
   bool right = true, empty = true;
   for (uint32_t round = 0; round < 200; round++)
   {
      Resources::DescriptorArray<Value> array(COUNT);
      empty = empty && !array.Find(COUNT - 1) && array.Load(COUNT - 1).words[0] == 0;
      // All of them need each chunk at the same time
      RunThreads([&](uint32_t thread) {
         for (uint32_t i = thread; i < COUNT; i += THREADS)
            array.FindOrCreate(i).StoreAlone(MakeValue(i + 1));
      });
      for (uint32_t i = 0; i < COUNT; i++)
         right = right && array.Load(i).words[0] == i + 1;
      uint32_t visited = 0;
      array.ForEach([&](uint32_t index, const Value& value) { visited += value.words[0] == index + 1; });
      right = right && visited == COUNT;
   }
   Check(empty, "DescriptorArray: nothing before a write");
   Check(right, "DescriptorArray: every write is there when threads create a chunk at once");
}

void TestStripedCounter()
{
   StripedCounter counter;
   RunThreads([&](uint32_t) {
      for (uint32_t i = 0; i < 100'000; i++)
         counter.Add();
   });
   Check(counter.Get() == 100'000 * THREADS, "StripedCounter: the sum of all the threads");
}

struct GuidLess
{
   bool operator()(const GUID& a, const GUID& b) const { return std::memcmp(&a, &b, sizeof(a)) < 0; }
};

// The private data of a D3D object
class Object
{
public:
   ~Object()
   {
      for (const auto& [guid, holder] : data)
         holder->Release();
   }

   HRESULT GetPrivateData(const GUID& guid, UINT* size, void* result)
   {
      std::scoped_lock lock(mutex);
      const auto it = data.find(guid);
      if (it == data.end())
         return DXGI_ERROR_NOT_FOUND;
      it->second->AddRef();
      std::memcpy(result, &it->second, sizeof(IUnknown*));
      *size = sizeof(IUnknown*);
      return S_OK;
   }

   HRESULT SetPrivateDataInterface(const GUID& guid, IUnknown* holder)
   {
      IUnknown* previous = nullptr;
      {
         std::scoped_lock lock(mutex);
         if (const auto it = data.find(guid); it != data.end())
         {
            previous = it->second;
            data.erase(it);
         }
         if (holder)
         {
            holder->AddRef();
            data[guid] = holder;
         }
      }
      if (previous)
         previous->Release();
      return S_OK;
   }

private:
   std::mutex mutex;
   std::map<GUID, IUnknown*, GuidLess> data;
};

struct CommonState
{
   uint64_t number = 0;
};

struct FewState
{
   static constexpr bool RARE_STATE = true;

   uint64_t number = 0;
};

struct LastState
{
   Object* object = nullptr;
   bool* found = nullptr;

   ~LastState() { *found = Lifetime::GetStateCached<LastState>(object) == this; }
};

template <typename State>
bool FollowsObjects()
{
   // Each thread's objects are at the same address one after the other, as the drivers' are
   std::atomic<bool> right = true;
   RunThreads([&](uint32_t thread) {
      alignas(Object) std::array<std::byte, sizeof(Object)> memory;
      for (uint64_t i = 1; i <= 100'000; i++)
      {
         Object* object = new (memory.data()) Object();
         const uint64_t number = i * THREADS + thread;
         const auto expect = [&](uint64_t expected) {
            const State* state = Lifetime::GetStateCached<State>(object);
            if ((state ? state->number : 0) != expected)
               right = false;
         };
         expect(0);
         if (i % 3 != 0)
         {
            Lifetime::SetState<State>(object, number);
            expect(number);
            expect(number);
         }
         if (i % 3 == 1)
         {
            Lifetime::SetState<State>(object, number + 1);
            expect(number + 1);
         }
         if (i % 4 == 0)
         {
            Lifetime::RemoveState<State>(object);
            expect(0);
         }
         object->~Object();
      }
   });
   return right;
}

void TestObjectStates()
{
   Check(FollowsObjects<CommonState>(), "GetStateCached: the state the object has now, at an address used before");
   Check(FollowsObjects<FewState>(), "GetStateCached: the same for a rare state");
   {
      Object object;
      bool found = true;
      Lifetime::SetState<LastState>(&object, &object, &found);
      Lifetime::GetStateCached<LastState>(&object);
      Lifetime::RemoveState<LastState>(&object);
      Check(!found, "GetStateCached: not a state that is being destroyed");
   }
   bool one = true;
   for (uint32_t round = 0; round < 2'000; round++)
   {
      Object shared;
      std::atomic<uint32_t> created = 0;
      RunThreads([&](uint32_t) {
         Lifetime::GetOrCreateState<CommonState>(&shared, [&] {
            created++;
            return new CommonState();
         });
      });
      one = one && created == 1;
   }
   Check(one, "GetOrCreateState: one state for all the threads");
}
} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   TestSeqlock();
   TestLookupCache();
   TestHeapTable();
   TestHeldHeap();
   TestDescriptorArray();
   TestStripedCounter();
   TestObjectStates();
   std::printf("%d failures\n", failures);
   return failures;
}
