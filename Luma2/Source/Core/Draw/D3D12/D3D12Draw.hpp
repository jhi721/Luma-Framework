#pragma once

#include <array>
#include <cstdint>

#include <d3d12.h>

#include "Draw/Draw.hpp"

namespace Luma {
namespace Draw {
namespace D3D12 {
void RecordRootSignature(ID3D12GraphicsCommandList* command_list, ID3D12RootSignature* root_signature);
void RecordRenderTargets(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* render_targets, BOOL single_range,
   const D3D12_CPU_DESCRIPTOR_HANDLE* depth_stencil);
void RecordViewports(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_VIEWPORT* viewports);
void RecordScissorRects(ID3D12GraphicsCommandList* command_list, UINT count, const D3D12_RECT* rects);
void RecordTopology(ID3D12GraphicsCommandList* command_list, D3D12_PRIMITIVE_TOPOLOGY topology);
void ForgetList(ID3D12GraphicsCommandList* command_list);

// The targets the game bound, their mirrors' handles where Luma swapped them in. The handles are the game's (or the mirrors') CPU descriptors.
struct BoundTargets
{
   std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> render_targets = {};
   UINT render_target_count = 0;
   D3D12_CPU_DESCRIPTOR_HANDLE depth = {}; // Zero without one
   uint64_t serial = 0; // Of the bind, unique in the process: the game may write other views to the same handles between two of them
};

BoundTargets GetBoundTargets(ID3D12GraphicsCommandList* command_list);

// Inside a Luma scope: restores recorded render targets, viewports, scissors, topology and pipeline only.
void Restore(ID3D12GraphicsCommandList* command_list);
// The game released the device: drop cached graphics and compute objects.
void ReleaseComputeDeviceObjects(ID3D12Device* device);
void ReleaseResourcePassObjects(ID3D12Device* device); // D3D12ResourcePasses.cpp
void ReleaseDeviceObjects(ID3D12Device* device);
} // namespace D3D12
} // namespace Draw
} // namespace Luma
