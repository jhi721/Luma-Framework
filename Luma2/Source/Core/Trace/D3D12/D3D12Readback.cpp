#include "Trace/D3D12/D3D12Readback.hpp"

#include "Draw/Draw.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Game/Game.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Trace/D3D12/D3D12Capture.hpp"
#include "Trace/GpuTimer.hpp"
#include "Trace/ResourceReadback.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

using Microsoft::WRL::ComPtr;

namespace Luma {
namespace Trace {
namespace Readback {
namespace D3D12 {
namespace {
using namespace Utils::Format::DXGI;

// A resource's mip copied into a readback buffer, one placed footprint per array slice
struct Copy
{
   ComPtr<ID3D12Resource> buffer;
   std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints;
   std::vector<UINT> rows;
   D3D12_RESOURCE_DESC desc = {};
   uint32_t mip = 0;
   DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN;
   std::string resource;
   bool mirrored = false; // Read from Luma's mirror of `resource`
};

// The armed call's views, a copy to read once the GPU made it, or a result there already (a constant buffer, an error)
struct Pending
{
   uint64_t request = 0;
   std::vector<std::variant<Copy, Result>> reads;
   // Compared only: the list the copies were recorded on, then the queue that executed it
   const void* command_list = nullptr;
   ComPtr<ID3D12CommandQueue> queue;
};

std::mutex mutex;
std::optional<Pending> pending;

// Records the copy of `mip` (every array slice) of `resource`, in `state`, into a new readback buffer, if it fits in `bytes_left`
std::expected<Copy, std::string> RecordCopy(ID3D12GraphicsCommandList* command_list, ID3D12Resource* resource, D3D12_RESOURCE_STATES state, uint32_t mip,
   uint64_t& bytes_left)
{
   ComPtr<ID3D12Device> device;
   if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
      return std::unexpected("the list's device couldn't be found");
   Copy copy = {.desc = resource->GetDesc(), .mip = mip};
   const D3D12_RESOURCE_DESC& desc = copy.desc;
   if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
      return std::unexpected("the view is of a buffer, not a texture");
   if (desc.SampleDesc.Count > 1)
      return std::unexpected("multisampled textures aren't read back on D3D12 yet");
   if (IsDepthStencil(desc.Format))
      return std::unexpected("depth stencil textures aren't read back on D3D12 yet");
   if (mip >= desc.MipLevels)
      return std::unexpected(std::format("mip {} is out of range ({} mips)", mip, desc.MipLevels));
   const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
   copy.footprints.resize(slices);
   copy.rows.resize(slices);
   UINT64 total = 0;
   for (UINT slice = 0; slice < slices; slice++)
   {
      UINT64 size = 0;
      device->GetCopyableFootprints(&desc, mip + slice * desc.MipLevels, 1, total, &copy.footprints[slice], &copy.rows[slice], nullptr, &size);
      total = (copy.footprints[slice].Offset + size + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
   }
   if (total > bytes_left)
      return std::unexpected(DescribeOverBudget(total, bytes_left));
   const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_READBACK};
   const D3D12_RESOURCE_DESC buffer_desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER,
      .Width = total,
      .Height = 1,
      .DepthOrArraySize = 1,
      .MipLevels = 1,
      .SampleDesc = {1, 0},
      .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&copy.buffer))))
      return std::unexpected("the readback buffer couldn't be created");
   bytes_left -= total;
   std::vector<D3D12_RESOURCE_BARRIER> barriers;
   for (UINT slice = 0; slice < slices; slice++)
   {
      if (state != D3D12_RESOURCE_STATE_COPY_SOURCE)
         barriers.push_back({.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
            .Transition = {resource, mip + slice * desc.MipLevels, state, D3D12_RESOURCE_STATE_COPY_SOURCE}});
   }
   // A UAV's writes are done before it's read as a copy source
   if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
      barriers.insert(barriers.begin(), D3D12_RESOURCE_BARRIER{.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV, .UAV = {resource}});
   if (!barriers.empty())
      command_list->ResourceBarrier(UINT(barriers.size()), barriers.data());
   for (UINT slice = 0; slice < slices; slice++)
   {
      const D3D12_TEXTURE_COPY_LOCATION destination = {.pResource = copy.buffer.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = copy.footprints[slice]};
      const D3D12_TEXTURE_COPY_LOCATION source = {.pResource = resource, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, .SubresourceIndex = mip + slice * desc.MipLevels};
      command_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
   }
   for (D3D12_RESOURCE_BARRIER& barrier : barriers)
   {
      if (barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION)
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
   }
   std::erase_if(barriers, [](const D3D12_RESOURCE_BARRIER& barrier) { return barrier.Type != D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; });
   if (!barriers.empty())
      command_list->ResourceBarrier(UINT(barriers.size()), barriers.data());
   copy.resource = Capture::GetObjectId(resource);
   return copy;
}

// After the copy's work finished on the GPU: its bytes in the .bin layout
Result Read(const Copy& copy)
{
   const D3D12_RESOURCE_DESC& desc = copy.desc;
   const D3D12_SUBRESOURCE_FOOTPRINT& first = copy.footprints.front().Footprint;
   Texture texture = {.dimension = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? "3d" : desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? "1d"
                                                                                                                                                      : "2d",
      .width = std::max(uint32_t(desc.Width >> copy.mip), 1u),
      .height = std::max(desc.Height >> copy.mip, 1u),
      .depth = first.Depth,
      .slices = uint32_t(copy.footprints.size()),
      .mip = copy.mip,
      .mips = desc.MipLevels,
      .format = uint32_t(desc.Format),
      .view_format = uint32_t(copy.view_format != DXGI_FORMAT_UNKNOWN ? copy.view_format : desc.Format),
      .row_pitch = first.RowPitch,
      .rows = copy.rows.front(),
      .block_compressed = IsBlockCompressed(desc.Format),
      .resource = copy.resource,
      .mirrored = copy.mirrored};
   void* mapped = nullptr;
   if (FAILED(copy.buffer->Map(0, nullptr, &mapped)))
      return {.error = "the readback buffer couldn't be mapped"};
   for (size_t slice = 0; slice < copy.footprints.size(); slice++)
   {
      // A placed footprint's depth slices follow each other, `rows` rows of RowPitch bytes each
      const auto* bytes = static_cast<const std::byte*>(mapped) + copy.footprints[slice].Offset;
      texture.bytes.insert(texture.bytes.end(), bytes, bytes + size_t(copy.rows[slice]) * first.RowPitch * first.Depth);
   }
   const D3D12_RANGE written = {};
   copy.buffer->Unmap(0, &written);
   return {.texture = std::move(texture)};
}

// Blocks until `queue` passed everything submitted to it so far
bool WaitForQueue(ID3D12CommandQueue* queue)
{
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12Fence> fence;
   if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || FAILED(queue->Signal(fence.Get(), 1)))
      return false;
   // A one off read: the stall is fine
   return SUCCEEDED(fence->SetEventOnCompletion(1, nullptr));
}

// The current back buffer, copied on a list of Luma's on the presenting queue
Result ReadBackBuffer(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue, uint32_t mip)
{
   ComPtr<IDXGISwapChain3> swapchain3;
   ComPtr<ID3D12Resource> back_buffer;
   // The game's image: its own buffer where Luma composes into the real one (in the common state, as a back buffer's present one)
   if (const ComPtr<IUnknown> game_buffer = Display::Swapchain::DXGI::GetGameBuffer(swapchain))
      game_buffer.As(&back_buffer);
   else if (FAILED(swapchain->QueryInterface(IID_PPV_ARGS(&swapchain3))) || FAILED(swapchain3->GetBuffer(swapchain3->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&back_buffer))))
      return {.error = "the swapchain has no back buffer"};
   if (!back_buffer)
      return {.error = "the swapchain has no back buffer"};
   // What the game drew is in its buffer's mirror while mirrors are swapped in (in the same state)
   if (ID3D12Resource* mirror = Resources::Mirrors::IsSwapping() ? Resources::Mirrors::FindMirror(back_buffer.Get()) : nullptr)
      back_buffer = mirror;
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> command_list;
   const D3D12_COMMAND_LIST_TYPE type = queue->GetDesc().Type;
   if (FAILED(queue->GetDevice(IID_PPV_ARGS(&device))) || FAILED(device->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator))) ||
      FAILED(device->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&command_list))))
      return {.error = "the readback command list couldn't be created"};
   // A back buffer is in the present state between frames
   uint64_t bytes_left = UINT64_MAX;
   std::expected<Copy, std::string> copy = RecordCopy(command_list.Get(), back_buffer.Get(), D3D12_RESOURCE_STATE_PRESENT, mip, bytes_left);
   command_list->Close();
   if (!copy)
      return {.error = std::move(copy.error())};
   ID3D12CommandList* const command_lists[] = {command_list.Get()};
   queue->ExecuteCommandLists(1, command_lists);
   if (!WaitForQueue(queue))
      return {.error = "the readback couldn't be waited for"};
   return Read(*copy);
}

// A view found at the armed call, copied on the call's list: from Luma's mirror of it while mirrors are swapped in (unless the game's is
// asked for)
std::variant<Copy, Result> CopyView(ID3D12GraphicsCommandList* command_list, const Target& target, const View& view, ID3D12Resource* resource,
   std::optional<D3D12_RESOURCE_STATES> state, DXGI_FORMAT view_format, uint64_t& bytes_left)
{
   if (!state)
      return Result{.error = "the list didn't transition the resource before the call, so its state isn't known (a render target or UAV is)"};
   // The mirror is in the original's state: it gets every barrier the original does
   ID3D12Resource* mirror = !target.original && Resources::Mirrors::IsSwapping() ? Resources::Mirrors::FindMirror(resource) : nullptr;
   std::expected<Copy, std::string> copy = RecordCopy(command_list, mirror ? mirror : resource, *state, view.mip, bytes_left);
   if (!copy)
      return Result{.error = std::move(copy.error())};
   copy->view_format = view.kind == ViewKind::Depth || view.kind == ViewKind::Stencil ? GetDepthReadFormat(view_format, view.kind == ViewKind::Stencil) : view_format;
   if (mirror)
   {
      // The game's view format names the game's texture: the mirror's own is how its data reads
      copy->view_format = DXGI_FORMAT_UNKNOWN;
      copy->resource = Capture::GetObjectId(resource);
      copy->mirrored = true;
   }
   return std::move(*copy);
}

std::variant<Copy, Result> CopyLumaPassView(ID3D12GraphicsCommandList* command_list, std::string_view name, const Target& target, const View& view,
   std::span<ID3D12Resource* const> targets, std::span<const DXGI_FORMAT> formats, std::span<const Shaders::Request> requests, uint64_t& bytes_left)
{
   switch (view.kind)
   {
   case ViewKind::RenderTarget:
      if (view.slot < targets.size() && targets[view.slot])
         return CopyView(command_list, target, view, targets[view.slot], D3D12_RESOURCE_STATE_RENDER_TARGET, formats[view.slot], bytes_left);
      break;
   case ViewKind::ShaderResource:
   {
      // Luma's textures sit in its table's registers, in its space; the game's views it reads stay bound in space 0
      const auto request = std::ranges::find_if(requests, [&](const Shaders::Request& value) {
         return value.slot == view.slot && Resources::Database::IsTexture(Resources::Database::Get(value.entry).kind);
      });
      if (view.slot >= Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER && request != requests.end())
      {
         ComPtr<ID3D12Device> device;
         if (FAILED(command_list->GetDevice(IID_PPV_ARGS(&device))))
            return Result{.error = "the list's device couldn't be found"};
         const uint64_t name_hash = Resources::Database::Get(request->entry).name_hash;
         const Resources::Database::D3D12::EntryResource found = Resources::Database::FindResource(device.Get(), name_hash);
         ID3D12Resource* const resource = found.resource.Get();
         if (!resource)
            return Result{.error = std::format("the Luma texture {} at slot {} has no resource", Resources::Database::Get(request->entry).name, view.slot)};
         // As this list moved it, else as tagged or as Luma's texture is tracked
         std::optional<D3D12_RESOURCE_STATES> state = Capture::D3D12::FindListState(command_list, resource);
         if (!state)
            state = found.state;
         return CopyView(command_list, target, view, resource, state, DXGI_FORMAT_UNKNOWN, bytes_left);
      }
      if (const std::optional<Capture::D3D12::BoundView> bound = Capture::D3D12::FindBoundView(command_list, ViewKind::ShaderResource, ShaderStage::Pixel, view.slot))
         return CopyView(command_list, target, view, bound->resource, bound->state, bound->format, bytes_left);
      break;
   }
   default: return Result{.error = "a Luma pass is read at its render targets (rtv) and shader resources (srv) only"};
   }
   return Result{.error = std::format("the Luma pass {} has no {} at slot {}", name, GetName(view.kind), view.slot)};
}

// Once the list executes: the results come with a later present
void SetPending(Pending copied, ID3D12GraphicsCommandList* command_list)
{
   copied.command_list = command_list;
   std::scoped_lock lock(mutex);
   pending = std::move(copied);
}
} // namespace

bool ReadAfterCall(const Game::D3D12::Call& call, Shaders::StageSet stages, bool handled)
{
   const std::shared_ptr<const Target> target = GetTarget();
   if (!target || target->views.front().kind == ViewKind::Swapchain || !target->luma_pass.empty() || !stages.Has(target->stage))
      return handled;
   const Shaders::Variants::D3D12::BoundPipeline bound = Shaders::Variants::D3D12::GetBoundPipeline(call.command_list);
   const Shaders::Database::Shader* shader = bound.tracked ? bound.tracked->shaders[size_t(target->stage)] : nullptr;
   if (!shader || shader->hash != target->hash || !CountCall())
      return handled;
   // The views are found before the call: a callback's own work after it doesn't change the list's record
   std::vector<std::variant<std::optional<Capture::D3D12::BoundView>, Result>> found;
   for (const View& view : target->views)
   {
      if (view.kind != ViewKind::ConstantBuffer)
      {
         if (view.space != 0)
         {
            found.emplace_back(Result{.error = "views outside space 0 aren't read back on D3D12 yet"});
            continue;
         }
         found.emplace_back(Capture::D3D12::FindBoundView(call.command_list, view.kind, target->stage, view.slot));
         continue;
      }
      std::optional<Capture::ConstantBuffer> buffer = Capture::D3D12::ReadConstantBuffer(call.command_list, target->stage, shader, view.slot, view.space);
      if (!buffer)
         found.emplace_back(Result{.error = std::format("the shader reads no constant buffer at b{} space{}", view.slot, view.space)});
      else if (buffer->contents.empty())
         found.emplace_back(Result{.error = "the constant buffer isn't in memory the CPU can read"});
      else
         found.emplace_back(Result{.constant_buffer = ConstantBuffer{std::move(buffer->id), buffer->first_constant, buffer->constant_count, std::move(buffer->contents)}});
   }
   if (!handled)
      Draw::RunOriginal(call);
   Pending copied = {.request = target->request};
   uint64_t bytes_left = target->max_bytes;
   for (size_t i = 0; i < found.size(); i++)
   {
      const View& view = target->views[i];
      if (Result* result = std::get_if<Result>(&found[i]))
         copied.reads.emplace_back(std::move(*result));
      else if (const std::optional<Capture::D3D12::BoundView>& bound_view = std::get<0>(found[i]))
         copied.reads.emplace_back(CopyView(call.command_list, *target, view, bound_view->resource, bound_view->state, bound_view->format, bytes_left));
      else
         copied.reads.emplace_back(Result{.error = std::format("the call has no {} at slot {} (space 0)", GetName(view.kind), view.slot)});
   }
   SetPending(std::move(copied), call.command_list);
   MarkCopied();
   return true;
}

void ReadAfterLumaPass(ID3D12GraphicsCommandList* command_list, std::string_view name, std::span<ID3D12Resource* const> targets,
   std::span<const DXGI_FORMAT> formats, std::span<const Shaders::Request> requests)
{
   const std::shared_ptr<const Target> target = GetTarget();
   if (!target || target->luma_pass.empty() || target->luma_pass != name || !CountCall())
      return;
   Pending copied = {.request = target->request};
   uint64_t bytes_left = target->max_bytes;
   for (const View& view : target->views)
      copied.reads.emplace_back(CopyLumaPassView(command_list, name, *target, view, targets, formats, requests, bytes_left));
   SetPending(std::move(copied), command_list);
   MarkCopied();
}

void CommitExecuted(ID3D12CommandQueue* queue, UINT count, ID3D12CommandList* const* command_lists)
{
   if (!IsArmed())
      return;
   std::scoped_lock lock(mutex);
   if (!pending || pending->queue)
      return;
   for (UINT i = 0; i < count; i++)
   {
      if (command_lists[i] && static_cast<const void*>(static_cast<ID3D12GraphicsCommandList*>(command_lists[i])) == pending->command_list)
         pending->queue = queue;
   }
}

void ReadBack(IDXGISwapChain* swapchain, ID3D12CommandQueue* queue)
{
   if (GpuTimer::IsNeeded())
      GpuTimer::Mark(queue);
   if (!IsArmed())
      return;
   const std::shared_ptr<const Target> target = GetTarget();
   if (!target)
      return;
   if (target->views.front().kind == ViewKind::Swapchain)
      return Finish(target->request, std::vector{ReadBackBuffer(swapchain, queue, target->views.front().mip)});
   std::optional<Pending> copied;
   {
      std::scoped_lock lock(mutex);
      // Its list may run in a later frame
      if (!pending || !pending->queue)
         return;
      copied = std::exchange(pending, std::nullopt);
   }
   // Waited for even when it's an earlier request's: its buffers are freed here
   const bool waited = WaitForQueue(copied->queue.Get());
   if (copied->request != target->request)
      return;
   if (!waited)
      return Finish(target->request, std::unexpected("the readback couldn't be waited for"));
   std::vector<Result> results;
   for (std::variant<Copy, Result>& read : copied->reads)
   {
      if (Result* result = std::get_if<Result>(&read))
      {
         results.push_back(std::move(*result));
         continue;
      }
      results.push_back(Read(std::get<Copy>(read)));
      // A pass's reads can add up to gigabytes
      read = Result{};
   }
   Finish(target->request, std::move(results));
}
} // namespace D3D12
} // namespace Readback
} // namespace Trace
} // namespace Luma
#endif
