#pragma once

#include <cstdint>
#include <initializer_list>
#include <span>
#include <string_view>

#include <d3d12.h>

#include "Common/Math.hpp"

namespace Luma {
namespace Draw {
namespace D3D12 {
struct PassTexture
{
   ID3D12Resource* resource = nullptr; // Null: a null descriptor, which reads zero
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // UNKNOWN: the resource's
   UINT first_mip = 0;
   UINT mips = 0; // 0: all from `first_mip` on. A target and an output have one.
};

struct PassTarget
{
   PassTexture texture;
   // Instead of the texture: a render target the list can bind already (GetBoundTargets), `texture.format` its format
   D3D12_CPU_DESCRIPTOR_HANDLE handle = {};
};

// What Luma's shaders of these passes read: `constants` as one cbuffer, `sources` from t0 and two static clamp samplers, all in space 0:
// s0 linear and s1 point in a draw, s0 point and s1 linear in a dispatch
struct PassInputs
{
   std::span<const PassTexture> sources;
   std::span<const uint32_t> constants; // Up to MAX_PASS_CONSTANTS
   uint32_t constants_register = 0;
};

inline constexpr size_t MAX_PASS_CONSTANTS = 48;
inline constexpr size_t MAX_PASS_TEXTURES = 16;
inline constexpr size_t MAX_PASS_TARGETS = 4;
inline constexpr D3D12_RENDER_TARGET_BLEND_DESC OPAQUE_BLEND = {.SrcBlend = D3D12_BLEND_ONE,
   .DestBlend = D3D12_BLEND_ZERO,
   .BlendOp = D3D12_BLEND_OP_ADD,
   .SrcBlendAlpha = D3D12_BLEND_ONE,
   .DestBlendAlpha = D3D12_BLEND_ZERO,
   .BlendOpAlpha = D3D12_BLEND_OP_ADD,
   .LogicOp = D3D12_LOGIC_OP_NOOP,
   .RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL};

// A pass over resources of any origin with a root signature of its own, from a draw event. The caller makes the barriers (sources
// readable by the stage, the target writable) and keeps the resources alive until the list executes. The recorded state is restored.
struct ResourcePass
{
   std::string_view name; // In trace
   uint64_t vertex_shader = 0; // "name"_h
   uint64_t pixel_shader = 0;
   PassInputs inputs;
   PassTarget target;
   std::span<const PassTarget> more_targets; // SV_Target1 and on, up to MAX_PASS_TARGETS in all, with the same `blend`
   Math::uint2 viewport_size;
   uint32_t vertex_count = 4; // 4: a strip; 3: one triangle
   D3D12_RENDER_TARGET_BLEND_DESC blend = OPAQUE_BLEND;
};

struct ResourceDispatch
{
   std::string_view name;
   uint64_t shader = 0;
   PassInputs inputs;
   std::span<const PassTexture> outputs; // From u0
   Math::uint2 groups;
};

// False, recording nothing, while Luma is off, the pass isn't valid, a shader isn't compiled or the device refuses an object
bool DrawResources(ID3D12GraphicsCommandList* command_list, const ResourcePass& pass);
bool DispatchResources(ID3D12GraphicsCommandList* command_list, const ResourceDispatch& pass);
} // namespace D3D12
} // namespace Draw
} // namespace Luma
