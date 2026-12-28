#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <utility>

#include <Unknwn.h>

namespace Luma {
namespace Hooks {
namespace Lifetime {
// Receives what was passed to Track (the device that created the object, or the swapchain's creator) and the object,
// which can't be used anymore. The object still holds its own references.
using DestroyCallback = void (*)(IUnknown* device, const IUnknown* object);

// A struct attached to the private data of a D3D11, D3D12 or DXGI object, destroyed with the object: the release of the
// object is the cleanup, there's no map to erase from. One per type and object.
using StateDestroy = void (*)(void* state, const void* object);

// False for an existing tracker or an object without private data.
bool Track(IUnknown* object, IUnknown* device, DestroyCallback on_destroy);

IUnknown* CreateStateHolder(void* state, const void* object, StateDestroy destroy);
void* GetStateFromHolder(IUnknown* holder);

// Unique within the process: the private data key of each state type is derived from the address of a variable of its own
template <typename T>
inline const uint8_t STATE_KEY = 0;

template <typename T>
GUID GetStateGuid()
{
   GUID guid = {0x4C554D41, 0x5354, 0x4154}; // "LUMA" "ST" "AT"
   const void* key = &STATE_KEY<T>;
   static_assert(sizeof(key) <= sizeof(guid.Data4));
   std::memcpy(guid.Data4, &key, sizeof(key));
   return guid;
}

// How many times an object got or lost a state of the type: a lookup remembered with this count holds while it hasn't changed.
// Alone in its cache line, every thread reads it.
template <typename T>
struct alignas(64) StateChanges
{
   std::atomic<uint64_t> count = 0;
   std::array<uint8_t, 64 - sizeof(count)> padding = {};
};

template <typename T>
inline StateChanges<T> state_changes;

inline uint64_t HashObject(const void* object)
{
   return (uint64_t(reinterpret_cast<uintptr_t>(object)) >> 4) * 0x9E3779B97F4A7C15ull;
}

// Few of the objects looked up have a state of a type with a `RARE_STATE` member: a lookup answers for most of the others from here
// alone, however many a thread goes through
template <typename T>
concept RareState = requires { requires T::RARE_STATE; };

class ObjectFilter
{
public:
   void Add(const void* object) { GetCount(object).fetch_add(1, std::memory_order_release); }

   void Remove(const void* object) { GetCount(object).fetch_sub(1, std::memory_order_release); }

   bool MayHave(const void* object) const { return counts[HashObject(object) >> 52].load(std::memory_order_acquire) != 0; }

private:
   std::atomic<uint32_t>& GetCount(const void* object) { return counts[HashObject(object) >> 52]; }

   std::array<std::atomic<uint32_t>, 4096> counts = {};
};

template <RareState T>
inline ObjectFilter rare_objects;

// Null if the object has none. Valid while the object is alive.
template <typename T, typename Object>
T* GetState(Object* object)
{
   IUnknown* holder = nullptr;
   UINT size = sizeof(holder);
   if (FAILED(object->GetPrivateData(GetStateGuid<T>(), &size, &holder)) || !holder || size != sizeof(holder))
      return nullptr;
   T* state = static_cast<T*>(GetStateFromHolder(holder));
   holder->Release(); // GetPrivateData added a reference, the object keeps its own
   return state;
}

// Attaches `value` (made with new) to the object, which owns it from then on. Null if the object has no private data.
template <typename T, typename Object>
T* AttachState(Object* object, T* value)
{
   if constexpr (RareState<T>)
      rare_objects<T>.Add(object);
   IUnknown* holder = CreateStateHolder(value, object, [](void* state, [[maybe_unused]] const void* owner) {
      // Before the delete, or other threads would find the state in their caches while it's destroyed
      state_changes<T>.count.fetch_add(1, std::memory_order_release);
      delete static_cast<T*>(state);
      if constexpr (RareState<T>)
         rare_objects<T>.Remove(owner);
   });
   const bool attached = SUCCEEDED(object->SetPrivateDataInterface(GetStateGuid<T>(), holder));
   state_changes<T>.count.fetch_add(1, std::memory_order_release);
   holder->Release();
   return attached ? value : nullptr;
}

// Constructs the state from `arguments`, replacing (and destroying) the existing one of this type. Null if the object has no
// private data.
template <typename T, typename Object, typename... Arguments>
T* SetState(Object* object, Arguments&&... arguments)
{
   return AttachState<T>(object, new T(std::forward<Arguments>(arguments)...));
}

// Held only on GetOrCreateState's slow path
std::mutex& GetAttachMutex();

// The object's state, or the one `create` makes (with new) when it has none. The check and the attach happen under one mutex,
// so threads attaching to the same object share one state. Null if the object has no private data.
template <typename T, typename Object, typename Create>
T* GetOrCreateState(Object* object, Create&& create)
{
   if (T* state = GetState<T>(object))
      return state;
   std::scoped_lock lock(GetAttachMutex());
   if (T* state = GetState<T>(object))
      return state;
   return AttachState<T>(object, create());
}

template <typename T, typename Object>
void RemoveState(Object* object)
{
   if (!object)
      return;
   object->SetPrivateDataInterface(GetStateGuid<T>(), nullptr);
   state_changes<T>.count.fetch_add(1, std::memory_order_release);
}

template <typename T>
struct CachedState
{
   const void* object = nullptr;
   T* state = nullptr;
   uint64_t changes = 0;
};

// How many objects a thread goes through on the path, a power of two: the state type's `CACHE_SIZE`. Without one it's of a context, a
// command list or a device, of which a thread uses few at a time.
template <typename T>
constexpr size_t GetCacheSize()
{
   if constexpr (requires { T::CACHE_SIZE; })
      return T::CACHE_SIZE;
   else
      return 4;
}

// The calling thread's entry for the object
template <typename T>
CachedState<T>& GetCacheEntry(const void* object)
{
   constexpr size_t SIZE = GetCacheSize<T>();
   static_assert((SIZE & (SIZE - 1)) == 0);
   thread_local std::array<CachedState<T>, SIZE> cache;
   return cache[size_t(HashObject(object) >> 32) & (SIZE - 1)];
}

// GetState on a hot path, for objects several threads use at once (a pipeline, a heap, a texture): private data takes the
// object's lock and a reference on the state, which threads fight over. That an object has none is remembered too.
template <typename T, typename Object>
T* GetStateCached(Object* object)
{
   if constexpr (RareState<T>)
   {
      if (!rare_objects<T>.MayHave(object))
         return nullptr;
   }
   CachedState<T>& entry = GetCacheEntry<T>(object);
   // Before the lookup: a change during it leaves an old count
   const uint64_t changes = state_changes<T>.count.load(std::memory_order_acquire);
   if (entry.object != object || entry.changes != changes)
      entry = {object, GetState<T>(object), changes};
   return entry.state;
}

// The same, with a state that is default constructed on first use. Null if the object has no private data.
template <typename T, typename Object>
T* GetOrCreateStateCached(Object* object)
{
   if (T* state = GetStateCached<T>(object))
      return state;
   return GetOrCreateState<T>(object, [] { return new T(); });
}
} // namespace Lifetime
} // namespace Hooks
} // namespace Luma
