#pragma once

#include <bitset>
#include <cstdint>

#include "Hooks/D3D11Functions.hpp"

namespace Luma {
namespace Hooks {
namespace DXGI {
// The swapchain functions hooked on request. Creation and the game's view of the swapchain are always hooked.
enum class Function : uint32_t
{
   Present,
   ResizeBuffers,
   SetFullscreenState,

   Count,
};

using Functions = std::bitset<size_t(Function::Count)>;
} // namespace DXGI

namespace D3D11 {
using Functions = std::bitset<size_t(Function::Count)>;
} // namespace D3D11

namespace D3D12 {
// The D3D12 functions hooked on request. Device creation, children's GetDevice and ExecuteCommandLists are always hooked. A
// graphics and compute pair (Set*RootSignature) is one function.
enum class Function : uint32_t
{
   // ID3D12Device
   CreatePipelineState, // Graphics, compute, stream, and those a game's pipeline library loads
   CreatePipelineLibrary,
   CreateRootSignature, // And CreateRootSignatureFromSubobjectInLibrary
   CreateStateObject, // And AddToStateObject
   CreateDescriptorHeap,
   CreateView, // Every kind of view and samplers
   CopyDescriptors, // CopyDescriptors and CopyDescriptorsSimple
   CreateResource, // Committed, placed and reserved resources, every version
   GetResourceAllocationInfo, // Every version
   // ID3D12Resource
   GetResourceDesc, // GetDesc and GetDesc1
   ResourcePool, // Release, Map, Unmap, GetGPUVirtualAddress

   // ID3D12GraphicsCommandList
   Reset,
   ClearState,
   SetPipelineState, // And SetPipelineState1
   SetRootSignature,
   OMSetRenderTargets,
   SetDescriptorHeaps,
   SetRootArguments, // Tables, root descriptors and constants, graphics and compute
   SetFixedState, // RSSetViewports, RSSetScissorRects, IASetPrimitiveTopology, OMSetBlendFactor, OMSetStencilRef
   SetVertexBuffers, // IASetVertexBuffers
   ResourceBarrier,
   Copy, // CopyResource, CopyTextureRegion, CopyBufferRegion, ResolveSubresource
   Clear, // ClearRenderTargetView, ClearDepthStencilView, ClearUnorderedAccessViewUint and Float
   Draw, // DrawInstanced, DrawIndexedInstanced, DispatchMesh
   Dispatch,
   ExecuteIndirect,
   ExecuteBundle,

   Count,
};

using Functions = std::bitset<size_t(Function::Count)>;
} // namespace D3D12

namespace Vulkan {
// The Vulkan functions hooked on request, in groups (LUMA_VULKAN_HOOKED_FUNCTIONS). Instance, surface, device, swapchain creation/destruction
// and QueuePresentKHR are always hooked.
enum class Function : uint32_t
{
   ShaderModule, // Creation and destruction, as in the ones below
   Pipeline,
   Resource, // Images, buffers, their views and samplers
   Memory, // Buffers bound to memory, and what the game maps
   Descriptor, // Set layouts, sets and their updates
   RenderPass, // Render passes and framebuffers, and their commands
   CommandBuffer, // Allocation, begin and secondary ones
   Queue, // Submits and waits. Always hooked.
   State, // Pipelines, descriptor sets, push constants and dynamic state set on a command buffer
   Draw, // Direct and indirect
   Dispatch,
   Copy, // Copies, blits, resolves, buffer fills, and mapped memory's flushes
   Clear, // Outside a render pass's load

   Count,
};

using Functions = std::bitset<size_t(Function::Count)>;
} // namespace Vulkan
} // namespace Hooks
} // namespace Luma
