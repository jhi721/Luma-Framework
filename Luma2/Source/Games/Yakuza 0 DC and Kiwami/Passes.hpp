#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string_view>

#include <d3d12.h>

#include "Draw/D3D12/D3D12Draw.hpp"
#include "Draw/D3D12/D3D12ResourcePasses.hpp"
#include "Common/Math.hpp"
#include "Resources/Resources.hpp"
#include "Utils/Hash.hpp"

// The game records its frame on several threads. The lists' GPU order is the frame's, their recording order isn't: a pass can be recorded
// after the one that reads it. What a frame leaves for another list carries the frame it was recorded in (a stamp), and the reader accepts
// the frames that can mean.
namespace Frames {
inline constexpr uint64_t NEVER = UINT64_MAX;

// The writer may be recorded after the reader: the last frame's stamp stands for this frame's too
constexpr bool IsThisOrLast(uint64_t stamp, uint64_t frame) { return stamp != NEVER && (stamp == frame || stamp + 1 == frame); }

// What is prepared for the next frame at the end of one, stamped with that next frame: the pass that does may already be recorded
constexpr bool IsThisOrNext(uint64_t stamp, uint64_t frame) { return stamp != NEVER && (stamp == frame || stamp == frame + 1); }

// What a history needs
constexpr bool IsLast(uint64_t stamp, uint64_t frame) { return stamp != NEVER && stamp + 1 == frame; }
} // namespace Frames

namespace Passes {
using Luma::Draw::D3D12::OPAQUE_BLEND;
using Luma::Draw::D3D12::PassTarget;
using Luma::Draw::D3D12::PassTexture;
using Luma::Math::uint2;
using Luma::operator""_h;
using Texture = Luma::Resources::Database::D3D12::Texture;

inline constexpr uint64_t COPY_VS = "YK_CopyVS"_h;
inline constexpr uint64_t COPY_PS = "YK_CopyPS"_h;
// The state our textures rest in between passes, unless said otherwise
inline constexpr D3D12_RESOURCE_STATES READABLE = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;

constexpr D3D12_RENDER_TARGET_BLEND_DESC MaskBlend(UINT write_mask)
{
   D3D12_RENDER_TARGET_BLEND_DESC blend = OPAQUE_BLEND;
   blend.RenderTargetWriteMask = UINT8(write_mask);
   return blend;
}

inline constexpr D3D12_RENDER_TARGET_BLEND_DESC ALPHA_ONLY = MaskBlend(D3D12_COLOR_WRITE_ENABLE_ALPHA);
inline constexpr D3D12_RENDER_TARGET_BLEND_DESC RGB_ONLY = MaskBlend(D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE);

// ---- The game's surfaces ----

// A render target or depth of the game: what its passes write now, so the upgraded mirror of an upgraded one
struct Surface
{
   ID3D12Resource* original = nullptr; // The game's own, which its barriers name
   uint64_t original_id = 0; // Tells it from a later resource at its address, 0 if unknown
   ID3D12Resource* resource = nullptr;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // The view's
   uint2 size;

   PassTexture Read() const;

   PassTarget Write() const { return {.texture = {.resource = resource, .format = format}}; }
};

// A view the game wrote, or the mirror's in its place. `resolve_mirror`: the first, and the mirror's wanted.
Surface GetSurface(D3D12_CPU_DESCRIPTOR_HANDLE view, bool resolve_mirror = false);

struct BoundSurfaces
{
   Luma::Draw::D3D12::BoundTargets targets;
   Surface color; // The first target
   Surface depth;

   bool HasColor() const { return color.resource != nullptr; }

   // The bound view itself
   PassTarget WriteColor() const { return {.texture = {.format = color.format}, .handle = targets.render_targets[0]}; }
};

// What the list has bound. Valid until this thread asks again.
const BoundSurfaces& GetBoundSurfaces(ID3D12GraphicsCommandList* command_list);

// A surface taken at a draw that writes it, for draws recorded on other threads
class LatchedSurface
{
public:
   void Latch(const Surface& new_surface, uint64_t frame);
   // Of this frame or the last, if the game still has it
   std::optional<Surface> Get(uint64_t frame) const;
   bool Holds(const Surface& other) const;

private:
   mutable std::shared_mutex mutex; // Guards the rest
   Surface surface;
   uint64_t stamp = Frames::NEVER;
};

// ---- Our textures ----

// The entry's texture, made again when the size or format changes, and kept alive by the list. It rests in `rest` between passes.
std::optional<Texture> GetTexture(ID3D12GraphicsCommandList* command_list, uint64_t name, uint2 size, DXGI_FORMAT format,
   D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATES rest = READABLE);
// The same, only if it exists
std::optional<Texture> FindTexture(ID3D12GraphicsCommandList* command_list, uint64_t name);
uint2 GetSize(const Texture& texture);
// They go once the lists that use them have executed
void ReleaseTextures(ID3D12Device* device, std::initializer_list<uint64_t> names);

// ---- Recording ----

// The list keeps the object alive until it has executed
bool Retain(ID3D12GraphicsCommandList* command_list, ID3D12Pageable* object);
void Transition(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
   UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
// A render target of ours
void Clear(ID3D12GraphicsCommandList* command_list, const Texture& target, const std::array<float, 4>& color);

template <size_t N>
std::span<const uint32_t> ToConstants(const std::array<float, N>& values)
{
   static_assert(N <= Luma::Draw::D3D12::MAX_PASS_CONSTANTS);
   return {reinterpret_cast<const uint32_t*>(values.data()), N};
}

struct Pass
{
   std::string_view name;
   uint64_t shader = 0;
   std::initializer_list<PassTexture> sources;
   std::span<const uint32_t> constants; // b0
   D3D12_RENDER_TARGET_BLEND_DESC blend = OPAQUE_BLEND;
};

// A fullscreen pass. The game's state is restored after it.
bool Draw(ID3D12GraphicsCommandList* command_list, const Pass& pass, const PassTarget& target, uint2 size);
// Into a texture of ours that rests READABLE
bool Draw(ID3D12GraphicsCommandList* command_list, const Pass& pass, const Texture& target);
bool Dispatch(ID3D12GraphicsCommandList* command_list, const Pass& pass, std::initializer_list<PassTexture> outputs, uint2 groups);

// ---- SMAA ----

struct Smaa
{
   PassTexture color; // Gamma encoded
   PassTexture predication; // An R8 edge factor
   bool predicated = false; // Else `predication` is only bound
   // SMAA T2x: the motion vectors, and the area texture's subsample of this frame's jitter (0 for none)
   PassTexture velocity;
   float subsample = 0.f;
};

bool DrawSmaa(ID3D12GraphicsCommandList* command_list, const Smaa& inputs, const PassTarget& target, uint2 size);
bool DrawRcas(ID3D12GraphicsCommandList* command_list, const PassTexture& source, const PassTarget& target, uint2 size, float sharpness);

// ---- Bloom ----

inline constexpr uint32_t BLOOM_MIPS = 4; // The game's levels, from half the source

// The blurred pyramid of `source` (all of its mips readable), alive until the list has executed. Null if it can't be drawn.
ID3D12Resource* DrawBloomLevels(ID3D12GraphicsCommandList* command_list, const PassTexture& source, uint2 size, float sigma);

// Init only
void RegisterShadersAndTextures();
} // namespace Passes
