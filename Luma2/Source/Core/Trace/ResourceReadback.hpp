#pragma once

#if DEVELOPMENT
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "Common/ShaderStage.hpp"

namespace Luma {
namespace Trace {
namespace Readback {
enum class ViewKind : uint8_t
{
   RenderTarget,
   ShaderResource,
   UnorderedAccess,
   Depth,
   Stencil,
   Swapchain, // The back buffer at present, before Luma's overlay
   Registered, // A texture of Luma's at present, by its name (Vulkan)
   ConstantBuffer, // Of a game shader's call
};

struct View
{
   ViewKind kind = ViewKind::RenderTarget;
   uint32_t slot = 0; // Of the swapchain: its place in a present with several (Vulkan)
   uint32_t mip = 0;
   uint32_t space = 0; // D3D12's register space, Vulkan's descriptor set
};

struct Target
{
   // All read at the same call. The swapchain and Luma's textures are read alone, at present.
   std::vector<View> views;
   // The call: the n-th call of the shader at `stage` in the frame (Track's instance), unused for the swapchain
   uint32_t hash = 0;
   ShaderStage stage = ShaderStage::Pixel;
   uint32_t instance = 0;
   // Instead of a game shader's call: the n-th (`instance`) run in the frame of Luma's pass of this name (its pixel shader's, as the
   // trace lists it). D3D12 fullscreen passes: their render targets and their pixel shader's resources, Luma textures included. Vulkan: the
   // targets, sources and outputs given to the pass.
   std::string luma_pass;
   std::string registered; // The texture's name, for ViewKind::Registered
   // What the copies of the views can add up to: one past it is refused, the smaller ones after it aren't
   uint64_t max_bytes = UINT64_MAX;
   // A mirrored view: read the game's resource instead of Luma's mirror of it
   bool original = false;
   uint64_t request = 0; // Which Read it is of, set by it

   bool IsPresent() const { return views.front().kind == ViewKind::Swapchain || views.front().kind == ViewKind::Registered; }
};

// One mip of a texture, every array or depth slice, as rows of `row_pitch` bytes ordered [slice][z][row] (the .bin layout)
struct Texture
{
   std::string dimension; // "1d", "2d", "3d"
   uint32_t width = 1;
   uint32_t height = 1;
   uint32_t depth = 1;
   uint32_t slices = 1;
   uint32_t mip = 0;
   uint32_t mips = 1;
   uint32_t samples = 1;
   uint32_t format = 0; // DXGI_FORMAT of the resource read
   uint32_t view_format = 0; // How to interpret the data
   uint32_t row_pitch = 0;
   uint32_t rows = 0;
   bool block_compressed = false;
   std::string resource; // The game's resource the view names
   bool mirrored = false; // Read from Luma's mirror of it
   std::vector<std::byte> bytes;
};

struct ConstantBuffer
{
   std::string resource;
   uint32_t first_constant = 0; // The bound range, 0 when the whole buffer is
   uint32_t constant_count = 0;
   std::vector<std::byte> contents; // Of the bound range
};

// One of the two, or the error
struct Result
{
   std::optional<Texture> texture;
   std::optional<ConstantBuffer> constant_buffer;
   std::string error;
};

// Pipe thread; one readback at a time: arms and waits until the deadline or `is_cancelled`; draw copies, present finishes, then disarms.
// A result per view, or why the call wasn't read.
std::expected<std::vector<Result>, std::string> Read(Target target, std::chrono::steady_clock::time_point deadline, const std::function<bool()>& is_cancelled = nullptr);

// Any thread, on the draw path
bool IsArmed();
// The armed target, null without one
std::shared_ptr<const Target> GetTarget();
// Which Read is running: a copy recorded for an earlier one (timed out) isn't this one's result
uint64_t GetRequest();
// Any thread, on the draw path, for a call of the armed shader at its stage: whether it is the armed instance
bool CountCall();
// Any thread: the API part copied the views at the call, the results come with a later present
void MarkCopied();
// Any thread: the call copied for `request` can't be used, the next frame's is copied
void Retry(uint64_t request);
// Any thread: the results of the Read `request`, a view each, or why there are none. Ignored once it's over: the armed one may be the next.
void Finish(uint64_t request, std::expected<std::vector<Result>, std::string> results);
// Presenting thread, after the API part read its copies: a pass not reached in a few frames is reported missing
void CompletePending();

// "The 40 MB of it are more than..." for a copy of `bytes` over `bytes_left`
std::string DescribeOverBudget(uint64_t bytes, uint64_t bytes_left);

// The view kind's name as luma_read_resource and luma_read_pass take it ("rtv", "srv", "uav", "depth", "stencil", "swapchain", "cb")
std::string_view GetName(ViewKind view);
std::optional<ViewKind> ParseViewKind(std::string_view name);
} // namespace Readback
} // namespace Trace
} // namespace Luma
#endif
