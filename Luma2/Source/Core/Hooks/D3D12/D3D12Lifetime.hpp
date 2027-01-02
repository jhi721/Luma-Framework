#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

#include <Unknwn.h>
#include <wrl/client.h>

struct ID3D12CommandList;
struct ID3D12CommandQueue;
struct ID3D12Device;
struct ID3D12GraphicsCommandList;

namespace Luma {
namespace Hooks {
namespace Lifetime {
namespace D3D12 {
// A Luma object command lists may bind (a variant, a mirror, a cbuffer), replaceable from another thread while lists
// that bound it are still recording. Only use it through Replace and Reference.
struct RetainedObject
{
   std::mutex mutex; // After any feature mutex held by the caller.
   Microsoft::WRL::ComPtr<IUnknown> object; // Under mutex
   // `object`, to compare only: it may be gone unless the list already holds it
   std::atomic<IUnknown*> current = nullptr;
};

// Drops Luma's own reference to the previous object: it lives on in the lists that bound it
void Replace(RetainedObject& retained, Microsoft::WRL::ComPtr<IUnknown> replacement);
// `list` (recorded on this thread) keeps the object alive until it has executed. Returns the object the list holds, the one
// to bind, or null.
IUnknown* Reference(ID3D12GraphicsCommandList* command_list, RetainedObject& retained);
// The same for an object that nothing replaces. False for a null one.
bool Retain(ID3D12GraphicsCommandList* command_list, IUnknown* object);
// After ExecuteCommandLists: the queue holds the lists' references until the GPU has passed this execution, and what it
// finished with is released. The lists keep theirs too, for a closed list executed again (or a bundle), until they're reset.
void MoveReferencesToQueue(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists);
// Null for a list without one. Not referenced: the list holds it. GetDevice takes a reference on an object every recording
// thread shares.
ID3D12Device* GetDevice(ID3D12GraphicsCommandList* command_list);
// The list is reset: what it recorded before is the queues' to release
void ForgetReferences(ID3D12GraphicsCommandList* command_list);
} // namespace D3D12
} // namespace Lifetime
} // namespace Hooks
} // namespace Luma
