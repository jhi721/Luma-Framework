#include "Trace/Vulkan/VulkanDebugDraw.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <atomic>
#include <expected>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <Windows.h>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Resources/Vulkan/VulkanResourceAllocator.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Trace/DebugDrawInternal.hpp"
#include "Trace/Vulkan/VulkanImageCopies.hpp"
#include "Tracking/Vulkan/VulkanPasses.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma {
namespace Trace {
namespace DebugDraw {
namespace Vulkan {
namespace {
using Internal::Slot;
using Readback::ViewKind;
using Resources::Allocator::Vulkan::AllocatedImage;
using Resources::Vulkan::Owned;
using Trace::Vulkan::BoundDescriptors;
using Trace::Vulkan::BoundView;
using Trace::Vulkan::Image;
using Trace::Vulkan::ToId;

constexpr uint32_t KIND_COUNT = uint32_t(Slot::Texture1DArray) - uint32_t(Slot::Texture2D) + 1;
static_assert(FIRST_SLOT == uint32_t(Slot::Texture2D) && SLOT_COUNT == KIND_COUNT * 2);

struct Snapshot
{
   VkDevice device = VK_NULL_HANDLE;
   AllocatedImage own;
   Owned owned_view;
   VkImageView view = VK_NULL_HANDLE;
   VkImageCreateInfo info = {};
   VkFormat view_format = VK_FORMAT_UNDEFINED;
   VkImageAspectFlagBits aspect = VK_IMAGE_ASPECT_COLOR_BIT;
   Slot slot = Slot::Texture2D;
   uint32_t shader_bits = 0; // Internal's
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   bool linear_filter = false;
};

// Bound where there is no snapshot, never read
struct Blanks
{
   VkDevice device = VK_NULL_HANDLE;
   std::array<AllocatedImage, 4> images; // 2D, multisampled 2D, 3D, 1D
   std::array<Owned, SLOT_COUNT> owned_views;
   std::array<VkImageView, SLOT_COUNT> views = {};
   bool ready = false; // In their layout
   VkQueue queue = VK_NULL_HANDLE; // The last one composition drew on
};

// A copy in a submit
struct Submitted
{
   VkDevice device = VK_NULL_HANDLE;
   VkQueue queue = VK_NULL_HANDLE;
   uint64_t generation = 0;
   std::shared_ptr<Snapshot> snapshot;
   VkFence fence = VK_NULL_HANDLE; // After it
   Owned owned_fence;
};

// More than the frames a game has in flight: a queue that is behind them doesn't get any more until it has made one
constexpr size_t MAX_UNFINISHED = 4;

// Of the target whose descriptor is in memory: known when the call is submitted, and copied in the next frames if it stays the same
struct Learned
{
   // This frame's: of the picked instance, or of the last call so far
   std::optional<BoundView> current;
   bool submitted = false;
   // The last frame's that had the call
   std::optional<BoundView> view;
   bool steady = false; // The same in two frames
};

// A call's view whose descriptor is in memory
struct LateView
{
   BoundDescriptors bound;
   ShaderStage stage = ShaderStage::Pixel;
   Readback::View view;
   int32_t local_index = 0; // The call's
   std::optional<BoundView> guess; // What was copied for it
};

// All below under Internal::mutex. The list owns the snapshots: one that nothing else holds is copied to again, or destroyed.
std::vector<std::shared_ptr<Snapshot>> snapshots;
std::shared_ptr<Snapshot> active_snapshot;
VkQueue active_queue = VK_NULL_HANDLE; // Whose later work alone can read it. Null once the GPU has made it: any queue's can.
std::vector<Submitted> submitting; // Between OnSubmit and OnSubmitted
std::atomic<bool> has_submitting = false;
// Made on another queue than composition's. No semaphore orders the two: composition would wait for work that may wait for the game's next submit or present.
// It shows the last copy that is finished instead, some frames old.
std::vector<Submitted> unfinished;
std::vector<Blanks> blanks;
Learned learned; // Of the current target
} // namespace

// The copies on a command buffer, in its Recording: dropped when the game records it again, so the GPU is done with them
struct Recorded
{
   uint64_t generation = 0;
   int32_t match_count = 0;
   int32_t captured_local_index = -1;
   std::shared_ptr<Snapshot> candidate; // Of a pass
   std::shared_ptr<Snapshot> address_snapshot; // Of a texture
   bool input_captured = false; // Of a texture the calls only read
   std::optional<LateView> late; // The last matching call's
   // Not shown anymore, but the command buffer still writes them
   std::vector<std::shared_ptr<Snapshot>> replaced;
   std::shared_ptr<Recorded> previous; // Of another target
   MatchedCall* running = nullptr; // Between BeginCall and EndCall
};

namespace {
VkImageViewType GetViewType(Slot slot)
{
   switch (slot)
   {
   case Slot::Texture2D:
   case Slot::Texture2DMS: return VK_IMAGE_VIEW_TYPE_2D;
   case Slot::Texture2DArray:
   case Slot::Texture2DMSArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
   case Slot::Texture3D: return VK_IMAGE_VIEW_TYPE_3D;
   case Slot::Texture1D: return VK_IMAGE_VIEW_TYPE_1D;
   default: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
   }
}

Slot GetSlot(const VkImageCreateInfo& info)
{
   const bool array = info.arrayLayers > 1;
   if (info.imageType == VK_IMAGE_TYPE_3D)
      return Slot::Texture3D;
   if (info.imageType == VK_IMAGE_TYPE_1D)
      return array ? Slot::Texture1DArray : Slot::Texture1D;
   if (info.samples != VK_SAMPLE_COUNT_1_BIT)
      return array ? Slot::Texture2DMSArray : Slot::Texture2DMS;
   return array ? Slot::Texture2DArray : Slot::Texture2D;
}

// The format of the view the shader reads: the unsigned one of a signed integer
VkFormat GetReadFormat(VkFormat format)
{
   static_assert(VK_FORMAT_R8_SINT - 1 == VK_FORMAT_R8_UINT && VK_FORMAT_R16_SINT - 1 == VK_FORMAT_R16_UINT && VK_FORMAT_R32G32B32A32_SINT - 1 == VK_FORMAT_R32G32B32A32_UINT);
   return Utils::Format::Vulkan::IsSint(format) ? VkFormat(format - 1) : format;
}

uint32_t GetIntegerBits(VkFormat format, VkImageAspectFlagBits aspect)
{
   if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT || Utils::Format::Vulkan::IsUint(format))
      return Internal::INTEGER_BIT;
   if (!Utils::Format::Vulkan::IsSint(format))
      return 0;
   const uint32_t sign = format < VK_FORMAT_A2R10G10B10_UNORM_PACK32 ? 1 : format < VK_FORMAT_R32_UINT ? 2
                                                                                                       : 3;
   return Internal::INTEGER_BIT | sign << Internal::SIGN_SHIFT;
}

uint32_t GetDimensionBits(const VkImageCreateInfo& info)
{
   return (info.imageType == VK_IMAGE_TYPE_3D ? Internal::DIM_BIT_3D : info.imageType == VK_IMAGE_TYPE_2D ? Internal::DIM_BIT_2D
                                                                                                          : 0u) |
      (info.samples != VK_SAMPLE_COUNT_1_BIT ? Internal::DIM_BIT_MS : 0u) | (info.arrayLayers > 1 ? Internal::DIM_BIT_ARRAY : 0u);
}

// The format a view of the copy has, or why there is none
std::expected<VkFormat, std::string> GetShownFormat(const Image& image, VkFormat view_format, VkImageAspectFlagBits aspect)
{
   if (aspect != VK_IMAGE_ASPECT_COLOR_BIT)
      return image.format;
   const DXGI_FORMAT own = Utils::Format::Vulkan::ToDXGI(image.format);
   const DXGI_FORMAT viewed = Utils::Format::Vulkan::ToDXGI(view_format);
   if (own == DXGI_FORMAT_UNKNOWN)
      return std::unexpected(std::format("images of VkFormat {} can't be shown", uint32_t(image.format)));
   const bool same_size = Utils::Format::DXGI::GetBitsPerPixel(viewed) == Utils::Format::DXGI::GetBitsPerPixel(own) &&
      Utils::Format::DXGI::IsBlockCompressed(viewed) == Utils::Format::DXGI::IsBlockCompressed(own);
   return same_size ? view_format : image.format;
}

// Under Internal::mutex
void DestroyUnused(VkDevice device)
{
   std::erase_if(snapshots, [&](const std::shared_ptr<Snapshot>& snapshot) { return snapshot->device == device && snapshot.use_count() == 1; });
}

std::expected<std::shared_ptr<Snapshot>, std::string> GetSnapshot(const DeviceDispatch& dispatch, const Image& image, VkFormat view_format,
   const VkImageSubresourceRange& range, VkImageAspectFlagBits aspect, const std::shared_ptr<Snapshot>& last)
{
   const VkFormat read_format = GetReadFormat(view_format);
   const VkImageCreateInfo info = GetCopyInfo(image, read_format, range);
   const auto matches = [&](const std::shared_ptr<Snapshot>& snapshot) {
      const VkImageCreateInfo& other = snapshot->info;
      return snapshot->device == dispatch.device && other.imageType == info.imageType && other.format == info.format &&
         other.extent.width == info.extent.width && other.extent.height == info.extent.height && other.extent.depth == info.extent.depth &&
         other.mipLevels == info.mipLevels && other.arrayLayers == info.arrayLayers && other.samples == info.samples && snapshot->view_format == view_format &&
         snapshot->aspect == aspect;
   };
   std::scoped_lock lock(Internal::mutex);
   // The command buffer's own last one, which only it and the list hold, is written again
   if (last && last.use_count() == 2 && matches(last))
      return last;
   if (const auto it = std::ranges::find_if(snapshots, [&](const std::shared_ptr<Snapshot>& snapshot) { return snapshot.use_count() == 1 && matches(snapshot); });
      it != snapshots.end())
      return *it;
   DestroyUnused(dispatch.device);
   std::optional<AllocatedImage> own = CreateImage(dispatch, info);
   if (!own)
      return std::unexpected("the device has no texture of its format, or no memory left for one");
   auto snapshot = std::make_shared<Snapshot>(Snapshot{
      .device = dispatch.device,
      .own = std::move(*own),
      .info = info,
      .view_format = view_format,
      .aspect = aspect,
      .slot = GetSlot(info),
      .shader_bits = GetDimensionBits(info) | GetIntegerBits(view_format, aspect),
      .format = aspect == VK_IMAGE_ASPECT_COLOR_BIT ? Utils::Format::Vulkan::ToDXGI(view_format) : Utils::Format::Vulkan::GetAspectFormat(view_format, aspect),
   });
   snapshot->view = Resources::Allocator::Vulkan::CreateView(Resources::Database::Vulkan::GetOwner(dispatch), snapshot->own.handle, GetViewType(snapshot->slot), read_format,
      {VkImageAspectFlags(aspect), 0, info.mipLevels, 0, info.arrayLayers}, snapshot->owned_view);
   if (snapshot->view == VK_NULL_HANDLE)
      return std::unexpected("the view of the copy couldn't be created");
   // Integers can't be filtered, depth and 32 bit floats aren't filtered by every device
   snapshot->linear_filter = aspect == VK_IMAGE_ASPECT_COLOR_BIT && !(snapshot->shader_bits & Internal::INTEGER_BIT) && Utils::Format::DXGI::GetBitsPerPixel(snapshot->format) <= 64 &&
      snapshot->format != DXGI_FORMAT_R32_FLOAT && snapshot->format != DXGI_FORMAT_R32G32_FLOAT;
   snapshots.push_back(snapshot);
   return snapshot;
}

// Copies the view to `last` or to another snapshot, splitting the pass the command buffer is in
std::expected<std::shared_ptr<Snapshot>, std::string> Capture(const DeviceDispatch& dispatch, CommandBuffer& recorded, const BoundView& bound, ViewKind kind, bool in_pass,
   const std::shared_ptr<Snapshot>& last)
{
   CommandBuffer::State& state = recorded.state;
   if (!bound.image || !bound.image->image)
      return std::unexpected(bound.buffer ? "it's a buffer: luma_read_pass reads it" : "its image isn't known");
   const Image& image = *bound.image->image;
   const VkImageAspectFlagBits aspect = Trace::Vulkan::GetAspect(kind, bound.image->range.aspectMask);
   if (std::optional<std::string> error = GetSplitError(recorded, in_pass))
      return std::unexpected(std::move(*error));
   if (const std::string_view error = GetCopyError(dispatch, recorded, image, aspect); !error.empty())
      return std::unexpected(std::string(error));
   const std::expected<VkFormat, std::string> format = GetShownFormat(image, bound.image->format, aspect);
   if (!format)
      return std::unexpected(format.error());
   Hooks::Scope::Guard scope;
   std::expected<std::shared_ptr<Snapshot>, std::string> snapshot = GetSnapshot(dispatch, image, *format, bound.image->range, aspect, last);
   if (!snapshot)
      return snapshot;
   if (in_pass)
      Trace::Vulkan::Suspend(dispatch, recorded);
   // Outside the game's pass the layout is the one now, not the one the pass left the image in
   const VkImageLayout layout = in_pass ? Trace::Vulkan::FindSuspendedLayout(state, image.handle, bound.image->range).value_or(bound.layout) : bound.layout;
   RecordCopy(dispatch, recorded.handle, image, bound.image->range, layout, (*snapshot)->own.handle, (*snapshot)->info, aspect);
   if (in_pass)
      Trace::Vulkan::Resume(dispatch, recorded);
   return snapshot;
}

// Under Internal::mutex, which changes of the target take: whether what was recorded or found for a target is for the one there is now
bool IsCurrent(uint64_t generation)
{
   return generation == Internal::target_generation.load(std::memory_order_relaxed);
}

// The target and its generation, which is what tells its copies from another's
struct PickedPass
{
   PassTarget target;
   Options options;
   uint64_t generation = 0;
};

std::optional<PickedPass> GetPickedPass()
{
   std::scoped_lock lock(Internal::mutex);
   if (!Internal::pass_target)
      return std::nullopt;
   return PickedPass{*Internal::pass_target, Internal::current_options, Internal::target_generation.load(std::memory_order_relaxed)};
}

struct PickedAddress
{
   uint64_t address = 0; // Null for none
   uint64_t generation = 0;
};

PickedAddress GetPickedAddress()
{
   if (Internal::pass_active.load(std::memory_order_acquire) || !Internal::target_address.load(std::memory_order_acquire))
      return {};
   std::scoped_lock lock(Internal::mutex);
   return {Internal::target_address.load(std::memory_order_relaxed), Internal::target_generation.load(std::memory_order_relaxed)};
}

Recorded& GetRecorded(CommandBuffer& command_buffer, uint64_t generation)
{
   std::shared_ptr<Recorded>& recorded = Trace::Vulkan::GetRecording(command_buffer).debug_draw;
   if (!recorded || recorded->generation != generation)
   {
      auto created = std::make_shared<Recorded>();
      created->generation = generation;
      created->previous = std::move(recorded);
      recorded = std::move(created);
   }
   return *recorded;
}

void SetProblem(uint64_t generation, std::string problem)
{
   std::scoped_lock lock(Internal::mutex);
   if (!problem.empty() && IsCurrent(generation))
      Internal::problem = std::move(problem);
}

void Replace(Recorded& state, std::shared_ptr<Snapshot>& current, std::shared_ptr<Snapshot> snapshot)
{
   if (current && current != snapshot)
      state.replaced.push_back(std::move(current));
   current = std::move(snapshot);
}

// Copies the view to `current`. False if it can't be: the problem is set.
bool CaptureTo(std::shared_ptr<Snapshot>& current, const DeviceDispatch& dispatch, CommandBuffer& recorded, Recorded& state, const BoundView& bound, ViewKind kind, bool in_pass)
{
   std::expected<std::shared_ptr<Snapshot>, std::string> snapshot = Capture(dispatch, recorded, bound, kind, in_pass, current);
   if (!snapshot)
   {
      SetProblem(state.generation, std::move(snapshot.error()));
      return false;
   }
   Replace(state, current, std::move(*snapshot));
   return true;
}

// A matching call's place among the command buffer's, or none if another one's is to be copied
std::optional<int32_t> CountCall(Recorded& state, const PassTarget& target)
{
   const int32_t local_index = state.match_count++;
   return target.instance < 0 || local_index == Internal::expected_local_offset.load(std::memory_order_relaxed) ? std::optional(local_index) : std::nullopt;
}

std::optional<ViewKind> GetViewKind(ViewMode mode)
{
   switch (mode)
   {
   case ViewMode::RenderTarget: return ViewKind::RenderTarget;
   case ViewMode::ShaderResource: return ViewKind::ShaderResource;
   case ViewMode::UnorderedAccess: return ViewKind::UnorderedAccess;
   case ViewMode::Depth: return ViewKind::Depth;
   case ViewMode::Stencil: return ViewKind::Stencil;
   case ViewMode::Resource: break;
   }
   return std::nullopt;
}

// The view of the call, which ran or was replaced
void CapturePass(const DeviceDispatch& dispatch, CommandBuffer& recorded, const MatchedCall& call)
{
   const std::optional<ViewKind> kind = GetViewKind(call.target.mode);
   if (!kind || !call.picked)
      return;
   Recorded& state = GetRecorded(recorded, call.generation);
   const Readback::View view = {.kind = *kind, .slot = call.target.slot, .space = call.target.space};
   const bool descriptor = view.kind == ViewKind::ShaderResource || view.kind == ViewKind::UnorderedAccess;
   std::optional<BoundView> found = call.changes.FindFrozen(view);
   const bool frozen = found.has_value();
   state.late.reset();
   const BoundDescriptors bound = Trace::Vulkan::GetBound(recorded.state, call.compute);
   if (!frozen && descriptor && Trace::Vulkan::AreInMemory(bound))
   {
      std::scoped_lock lock(Internal::mutex);
      found = IsCurrent(state.generation) && learned.steady ? learned.view : std::nullopt;
      state.late = {bound, call.target.stage, view, call.local_index, found};
      if (!found)
         return;
   }
   else if (!frozen)
      found = Trace::Vulkan::FindBoundView(*dispatch.objects, recorded, view, call.target.stage);
   if (!found && !descriptor && recorded.state.inherited_pass)
      return SetProblem(state.generation, "the draw is in a secondary command buffer's render pass, which can't be split");
   if (!found)
      return SetProblem(state.generation, Trace::Vulkan::DescribeMissing(view));
   if (!frozen && found->image && found->image->image && dispatch.objects->images.Find(found->image->image->handle) != found->image->image)
      return SetProblem(state.generation, "the image was destroyed since the last frame");
   if (CaptureTo(state.candidate, dispatch, recorded, state, *found, *kind, !call.compute))
      state.captured_local_index = call.local_index;
}

void CaptureAddress(const DeviceDispatch& dispatch, CommandBuffer& recorded, uint64_t generation, const BoundView& found, bool in_pass)
{
   Recorded& state = GetRecorded(recorded, generation);
   CaptureTo(state.address_snapshot, dispatch, recorded, state, found, ViewKind::ShaderResource, in_pass);
}

// Under Internal::mutex
void Show(std::shared_ptr<Snapshot> snapshot, VkQueue queue)
{
   Internal::snapshot_info = {.valid = true,
      .format = snapshot->format,
      .size = {snapshot->info.extent.width, snapshot->info.extent.height, std::max(snapshot->info.extent.depth, snapshot->info.arrayLayers), snapshot->info.mipLevels}};
   Internal::problem.clear();
   active_snapshot = std::move(snapshot);
   active_queue = queue;
}

// Under Internal::mutex
void AddSubmitting(const DeviceDispatch& dispatch, VkQueue queue, uint64_t generation, std::shared_ptr<Snapshot> snapshot)
{
   submitting.push_back({.device = dispatch.device, .queue = queue, .generation = generation, .snapshot = std::move(snapshot)});
   has_submitting.store(true, std::memory_order_relaxed);
}

// Under Internal::mutex
std::vector<Submitted> TakeSubmitting(VkQueue queue)
{
   std::vector<Submitted> taken;
   for (Submitted& copy : submitting)
   {
      if (copy.queue == queue)
         taken.push_back(std::move(copy));
   }
   std::erase_if(submitting, [](const Submitted& copy) { return !copy.snapshot; });
   has_submitting.store(!submitting.empty(), std::memory_order_relaxed);
   return taken;
}

// Under Internal::mutex, right after the copy's submit. False when nothing would tell that it's made.
bool AddUnfinished(const DeviceDispatch& dispatch, Submitted copy)
{
   if (std::ranges::count(unfinished, dispatch.device, &Submitted::device) >= ptrdiff_t(MAX_UNFINISHED))
      return false;
   const VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   if (dispatch.functions.CreateFence(dispatch.device, &info, nullptr, &copy.fence) != VK_SUCCESS)
      return false;
   copy.owned_fence = Owned(Resources::Database::Vulkan::GetOwner(dispatch), &Hooks::Vulkan::DeviceFunctions::DestroyFence, copy.fence);
   if (dispatch.functions.QueueSubmit(copy.queue, 0, nullptr, copy.fence) != VK_SUCCESS)
      return false;
   unfinished.push_back(std::move(copy));
   return true;
}

// Under Internal::mutex: the last one that the GPU has made
void ShowFinished(const DeviceDispatch& dispatch)
{
   std::erase_if(unfinished, [&](Submitted& copy) {
      if (copy.device != dispatch.device || !Hooks::Vulkan::IsOver(dispatch.functions, dispatch.device, copy.fence, 0))
         return false;
      if (IsCurrent(copy.generation))
         Show(std::move(copy.snapshot), VK_NULL_HANDLE);
      return true;
   });
}

bool IsImage(const std::optional<BoundView>& view)
{
   return view && view->image && view->image->image;
}

// The place of the picked instance in a command buffer that is submitted: negative for its last call. None if another one has it.
std::optional<int32_t> PickCall(const DeviceDispatch& dispatch, VkQueue queue, const Recorded& state)
{
   std::scoped_lock lock(Internal::mutex);
   if (!IsCurrent(state.generation))
      return std::nullopt;
   if (state.address_snapshot)
      AddSubmitting(dispatch, queue, state.generation, state.address_snapshot);
   if (state.match_count == 0 || !Internal::pass_target)
      return std::nullopt;
   const int32_t instance = Internal::pass_target->instance;
   const int32_t first = Internal::frame_instance_counter.fetch_add(state.match_count, std::memory_order_relaxed);
   if (instance < 0)
      return -1;
   if (instance < first || instance >= first + state.match_count)
      return std::nullopt;
   // The next frame's copy is made there
   Internal::expected_local_offset.store(instance - first, std::memory_order_relaxed);
   return instance - first;
}

std::optional<Blanks> CreateBlanks(const DeviceDispatch& dispatch)
{
   Blanks created = {.device = dispatch.device};
   constexpr std::array<std::pair<VkImageType, VkSampleCountFlagBits>, 4> KINDS = {
      {{VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_1_BIT}, {VK_IMAGE_TYPE_2D, VK_SAMPLE_COUNT_4_BIT}, {VK_IMAGE_TYPE_3D, VK_SAMPLE_COUNT_1_BIT}, {VK_IMAGE_TYPE_1D, VK_SAMPLE_COUNT_1_BIT}}};
   for (size_t i = 0; i < KINDS.size(); i++)
   {
      std::optional<AllocatedImage> own = CreateImage(dispatch, {
                                                                   .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                                                   .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                                                                   .imageType = KINDS[i].first,
                                                                   .format = VK_FORMAT_R8G8B8A8_UNORM,
                                                                   .extent = {1, 1, 1},
                                                                   .mipLevels = 1,
                                                                   .arrayLayers = 1,
                                                                   .samples = KINDS[i].second,
                                                                   .tiling = VK_IMAGE_TILING_OPTIMAL,
                                                                   .usage = VK_IMAGE_USAGE_SAMPLED_BIT,
                                                                });
      if (!own)
         return std::nullopt;
      created.images[i] = std::move(*own);
   }
   // By slot, from t2: 2D, 2DMS, 2DArray, 2DMSArray, 3D, 1D, 1DArray
   constexpr std::array<uint8_t, KIND_COUNT> IMAGES = {0, 1, 0, 1, 2, 3, 3};
   for (uint32_t i = 0; i < SLOT_COUNT; i++)
   {
      const uint32_t kind = i % KIND_COUNT;
      created.views[i] = Resources::Allocator::Vulkan::CreateView(Resources::Database::Vulkan::GetOwner(dispatch), created.images[IMAGES[kind]].handle,
         GetViewType(Slot(FIRST_SLOT + kind)), i < KIND_COUNT ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_R8G8B8A8_UINT, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, created.owned_views[i]);
      if (created.views[i] == VK_NULL_HANDLE)
         return std::nullopt;
   }
   return created;
}

// Under Internal::mutex
Blanks* GetBlanks(const DeviceDispatch& dispatch)
{
   if (const auto it = std::ranges::find(blanks, dispatch.device, &Blanks::device); it != blanks.end())
      return &*it;
   std::optional<Blanks> created = CreateBlanks(dispatch);
   return created ? &blanks.emplace_back(std::move(*created)) : nullptr;
}
} // namespace

std::unique_ptr<MatchedCall> BeginCall(CommandBuffer& recorded, const Pipeline& pipeline, bool compute)
{
   const std::optional<PickedPass> picked = Internal::pass_active.load(std::memory_order_acquire) ? GetPickedPass() : std::nullopt;
   if (!picked || !picked->target.luma_pass.empty())
      return nullptr;
   const PassTarget& target = picked->target;
   const Shaders::Database::Shader* shader = pipeline.shaders[size_t(target.stage)];
   if (!shader || !Internal::MatchesPassIdentity(target, picked->options, pipeline.hash, shader->hash, uintptr_t(ToId(pipeline.handle)), GetCurrentThreadId()))
      return nullptr;
   Recorded& state = GetRecorded(recorded, picked->generation);
   auto call = std::make_unique<MatchedCall>(MatchedCall{.target = target, .options = picked->options, .generation = picked->generation, .compute = compute});
   call->local_index = state.match_count;
   call->picked = CountCall(state, target).has_value();
   state.running = call.get();
   return call;
}

void BeforeOriginal(const DeviceDispatch& dispatch, CommandBuffer& recorded, MatchedCall& call)
{
   call.ran = true;
   if (call.picked && (call.options.freeze_inputs || call.options.disable_blends))
      Internal::SetOptionProblem(call.generation, call.changes.Apply(dispatch, recorded, call.compute, call.options, call.generation));
}

void AfterOriginal(const DeviceDispatch& dispatch, CommandBuffer& recorded, MatchedCall& call)
{
   call.changes.Undo(dispatch, recorded);
   CapturePass(dispatch, recorded, call);
}

void EndCall(const DeviceDispatch& dispatch, CommandBuffer& recorded, MatchedCall& call)
{
   if (const std::shared_ptr<Recorded>& state = recorded.recording->debug_draw; state && state->running == &call)
      state->running = nullptr;
   if (call.ran || !call.picked)
      return;
   if (call.options.freeze_inputs || call.options.disable_blends)
      Internal::SetOptionProblem(call.generation, "the game's module replaced the call: only the game's own draw can be frozen or drawn without blending");
   if (!call.options.replaced_pass)
      return CapturePass(dispatch, recorded, call);
   if (!call.captured)
      SetProblem(call.generation, "no pass of Luma's in place of the call has such a view");
}

void CaptureCall(const DeviceDispatch& dispatch, CommandBuffer& recorded, bool compute)
{
   const auto [address, generation] = GetPickedAddress();
   const BoundDescriptors bound = address ? Trace::Vulkan::GetBound(recorded.state, compute) : BoundDescriptors();
   if (!address || Trace::Vulkan::AreInMemory(bound))
      return;
   // Its attachments are copied at the end of the pass. What the calls only read is copied once.
   bool written = false;
   const std::optional<BoundView> found = Trace::Vulkan::FindBoundImage(*dispatch.objects, bound, address, written);
   if (!found || (!written && std::exchange(GetRecorded(recorded, generation).input_captured, true)))
      return;
   CaptureAddress(dispatch, recorded, generation, *found, !compute);
}

void CaptureLumaPass(const DeviceDispatch& dispatch, CommandBuffer& recorded, std::string_view name, std::span<const Readback::Vulkan::PassView> views)
{
   const auto bind = [&](const Readback::Vulkan::PassView& view) {
      if (view.buffer.buffer != VK_NULL_HANDLE)
         return Readback::Vulkan::DescribeBuffer(dispatch, view);
      return BoundView{.image = std::make_shared<Trace::Vulkan::ImageView>(Readback::Vulkan::Describe(dispatch, *view.image)), .layout = view.image->layout};
   };
   if (!Internal::pass_active.load(std::memory_order_acquire))
   {
      const auto [address, generation] = GetPickedAddress();
      const auto found = std::ranges::find_if(views, [address](const Readback::Vulkan::PassView& view) { return view.image && *view.image && ToId(view.image->image) == address; });
      if (address && found != views.end())
         CaptureAddress(dispatch, recorded, generation, bind(*found), false);
      return;
   }
   const std::optional<PickedPass> picked = GetPickedPass();
   const PassTarget* const target = picked ? &picked->target : nullptr;
   if (target && target->luma_pass.empty() && picked->options.replaced_pass)
   {
      // In a callback of the picked call. The last one that has the view is shown, a compute one's output for a target too.
      Recorded& state = GetRecorded(recorded, picked->generation);
      const std::optional<ViewKind> wanted = state.running && state.running->picked ? GetViewKind(target->mode) : std::nullopt;
      if (!wanted)
         return;
      auto view = Readback::Vulkan::FindView(name, views, *wanted, target->slot);
      if (!view && (*wanted == ViewKind::RenderTarget || *wanted == ViewKind::UnorderedAccess))
         view = Readback::Vulkan::FindView(name, views, *wanted == ViewKind::RenderTarget ? ViewKind::UnorderedAccess : ViewKind::RenderTarget, target->slot);
      if (!view || !CaptureTo(state.candidate, dispatch, recorded, state, bind(**view), (*view)->kind, false))
         return;
      state.captured_local_index = state.running->local_index;
      state.running->captured = true;
      state.late.reset();
      return;
   }
   const std::optional<ViewKind> kind = target && !target->luma_pass.empty() && target->luma_pass == name ? GetViewKind(target->mode) : std::nullopt;
   if (!kind)
      return;
   Recorded& state = GetRecorded(recorded, picked->generation);
   const std::optional<int32_t> local_index = CountCall(state, *target);
   if (!local_index)
      return;
   const std::expected<const Readback::Vulkan::PassView*, std::string> view = Readback::Vulkan::FindView(name, views, *kind, target->slot, target->space);
   if (!view)
      return SetProblem(state.generation, view.error());
   if (CaptureTo(state.candidate, dispatch, recorded, state, bind(**view), *kind, false))
      state.captured_local_index = *local_index;
}

void CapturePassEnd(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   const auto [address, generation] = GetPickedAddress();
   CommandBuffer* recorded = address ? Trace::Vulkan::FindCommandBuffer(dispatch, command_buffer) : nullptr;
   if (!recorded)
      return;
   const CommandBuffer::State& state = recorded->state;
   const auto capture = [&](const std::shared_ptr<const Trace::Vulkan::ImageView>& view, VkImageLayout layout) {
      if (!view || !view->image || ToId(view->image->handle) != address)
         return false;
      CaptureAddress(dispatch, *recorded, generation, {.image = view, .layout = layout}, false);
      return true;
   };
   if (state.render_pass)
   {
      for (size_t i = 0; i < state.attachments.size() && i < state.render_pass->attachments.size(); i++)
      {
         if (capture(state.attachments[i], state.render_pass->attachments[i].finalLayout))
            return;
      }
      return;
   }
   // Nothing may come between the parts of a suspended one
   if (!state.splittable)
      return SetProblem(generation, state.unsplittable.empty() ? std::string() : std::format("its render pass can't be split: {}", state.unsplittable));
   for (const Trace::Vulkan::Attachment& attachment : state.targets.colors)
   {
      if (capture(attachment.view, attachment.layout))
         return;
   }
   capture(state.targets.depth.view, state.targets.depth.layout);
}

void OnExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries)
{
   CommandBuffer* recorded = Trace::Vulkan::FindCommandBuffer(dispatch, command_buffer);
   if (!recorded)
      return;
   for (const VkCommandBuffer handle : secondaries)
   {
      const std::shared_ptr<const CommandBuffer> secondary = dispatch.objects->command_buffers.Find(handle);
      if (!secondary || !secondary->recording)
         continue;
      OnExecuteFrozen(recorded->recording, secondary->recording);
      const std::shared_ptr<const Recorded> executed = secondary->recording->debug_draw;
      // One recorded before the target was picked can run again
      if (!executed || executed->generation != Internal::target_generation.load(std::memory_order_acquire))
         continue;
      Recorded& state = GetRecorded(*recorded, executed->generation);
      if (executed->captured_local_index >= 0)
      {
         Replace(state, state.candidate, executed->candidate);
         state.captured_local_index = state.match_count + executed->captured_local_index;
      }
      // One whose view isn't learned yet has no copy
      if (executed->late || executed->captured_local_index >= 0)
         state.late = executed->late;
      if (executed->late)
         state.late->local_index += state.match_count;
      state.match_count += executed->match_count;
      if (executed->address_snapshot)
         Replace(state, state.address_snapshot, executed->address_snapshot);
   }
}

void OnSubmit(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers)
{
   if (has_submitting.load(std::memory_order_relaxed))
   {
      std::scoped_lock lock(Internal::mutex);
      TakeSubmitting(queue); // Of a submit that failed
   }
   const uint64_t generation = Internal::target_generation.load(std::memory_order_acquire);
   for (const VkCommandBuffer handle : command_buffers)
   {
      const std::shared_ptr<const CommandBuffer> command_buffer = dispatch.objects->command_buffers.Find(handle);
      if (!command_buffer || !command_buffer->recording)
         continue;
      OnSubmitFrozen(command_buffer->recording);
      const std::shared_ptr<const Recorded> state = command_buffer->recording->debug_draw;
      const std::optional<int32_t> picked = state && state->generation == generation ? PickCall(dispatch, queue, *state) : std::nullopt;
      if (!picked)
         continue;
      const auto is_picked = [&](int32_t local_index) { return *picked < 0 || local_index == *picked; };
      // The view of the call whose descriptors are in memory now
      const LateView* const late = state->late && is_picked(state->late->local_index) ? &*state->late : nullptr;
      const std::optional<BoundView> found = late ? Trace::Vulkan::FindBoundDescriptor(*dispatch.objects, late->bound, late->view, late->stage) : std::nullopt;
      std::scoped_lock lock(Internal::mutex);
      if (!IsCurrent(state->generation))
         continue;
      if (late)
      {
         learned.current = found;
         learned.submitted = true;
         // What was copied for it isn't what it reads
         if (!IsImage(found) || late->guess != found)
            continue;
      }
      if (state->candidate && state->captured_local_index >= 0 && is_picked(state->captured_local_index))
         AddSubmitting(dispatch, queue, state->generation, state->candidate);
   }
}

void OnSubmitted(const DeviceDispatch& dispatch, VkQueue queue)
{
   if (!has_submitting.load(std::memory_order_relaxed))
      return;
   std::scoped_lock lock(Internal::mutex);
   std::vector<Submitted> taken = TakeSubmitting(queue);
   std::erase_if(taken, [](const Submitted& copy) { return !IsCurrent(copy.generation); });
   if (taken.empty())
      return;
   Internal::captured_this_frame = true;
   const auto own = std::ranges::find(blanks, dispatch.device, &Blanks::device);
   if (own != blanks.end() && own->queue == queue)
      return Show(std::move(taken.back().snapshot), queue);
   AddUnfinished(dispatch, std::move(taken.back()));
   if (!active_snapshot)
      Internal::problem = "the copy is on another queue than Luma's image, and the GPU hasn't made one yet";
}

bool Bind(const DeviceDispatch& dispatch, VkQueue queue, VkCommandBuffer command_buffer, VkDescriptorSet set, std::shared_ptr<const void>& kept, uint32_t& custom_data_2,
   float& custom_data_3)
{
   std::scoped_lock lock(Internal::mutex);
   kept.reset();
   Blanks* own = GetBlanks(dispatch);
   if (!own)
      return false;
   if (!std::exchange(own->ready, true))
   {
      for (const AllocatedImage& image : own->images)
         Trace::Vulkan::MoveImage(dispatch, command_buffer, image.handle, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
   }
   own->queue = queue;
   ShowFinished(dispatch);
   const Snapshot* shown = IsActive() && active_snapshot && active_snapshot->device == dispatch.device && (!active_queue || active_queue == queue) && Internal::HasFreshSnapshotLocked() ? active_snapshot.get() : nullptr;
   const uint32_t shown_slot = shown ? uint32_t(shown->slot) + (shown->shader_bits & Internal::INTEGER_BIT ? KIND_COUNT : 0) : 0;
   std::array<VkDescriptorImageInfo, SLOT_COUNT> images;
   std::array<VkWriteDescriptorSet, SLOT_COUNT> writes;
   for (uint32_t i = 0; i < SLOT_COUNT; i++)
   {
      images[i] = {.imageView = shown_slot == FIRST_SLOT + i ? shown->view : own->views[i], .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = set,
         .dstBinding = FIRST_SLOT + i,
         .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
         .pImageInfo = &images[i]};
   }
   dispatch.functions.UpdateDescriptorSets(dispatch.device, uint32_t(writes.size()), writes.data(), 0, nullptr);
   if (shown)
   {
      if (!active_queue)
         Trace::Vulkan::MoveImage(dispatch, command_buffer, shown->own.handle, {Utils::Format::Vulkan::GetAspects(shown->info.format), 0, shown->info.mipLevels, 0, shown->info.arrayLayers},
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL); // For this queue's caches: the layout stays
      kept = active_snapshot;
      Options effective = ResolveBindOptions(Internal::current_options, shown->format);
      effective.bilinear &= shown->linear_filter;
      custom_data_2 = PackFlags(effective, shown->shader_bits | Internal::BOUND_BIT);
      custom_data_3 = float(std::clamp(effective.mip_level, 0, int32_t(shown->info.mipLevels) - 1));
   }
   else if (!snapshots.empty() && !IsActive())
      DestroyUnused(dispatch.device);
   return true;
}

void Release(VkDevice device)
{
   std::scoped_lock lock(Internal::mutex);
   if (active_snapshot && active_snapshot->device == device)
   {
      active_snapshot.reset();
      Internal::snapshot_info = {};
   }
   learned = {};
   for (std::vector<Submitted>* const copies : {&submitting, &unfinished})
      std::erase_if(*copies, [&](const Submitted& copy) { return copy.device == device; });
   // The device is idle: command buffers that still hold some don't run
   std::erase_if(snapshots, [&](const std::shared_ptr<Snapshot>& snapshot) { return snapshot->device == device; });
   std::erase_if(blanks, [&](const Blanks& own) { return own.device == device; });
   Internal::ResetVulkanFrozenInputsLocked();
}
} // namespace Vulkan

namespace Internal {
void ClearVulkanStateLocked(bool clear_learned)
{
   Vulkan::active_snapshot.reset();
   Vulkan::active_queue = VK_NULL_HANDLE;
   if (!clear_learned)
      return;
   Vulkan::learned = {};
   ResetVulkanFrozenInputsLocked();
}

void EndVulkanFrameLocked()
{
   Vulkan::Learned& learned = Vulkan::learned;
   if (!std::exchange(learned.submitted, false))
      return;
   learned.steady = Vulkan::IsImage(learned.current) && learned.view == learned.current;
   learned.view = std::exchange(learned.current, std::nullopt);
   if (!learned.steady)
      problem = learned.view ? "its image changes from frame to frame, and the game writes its descriptor after recording the call"
                             : "the call has no such view, or its descriptor isn't in memory the CPU can read";
}
} // namespace Internal
} // namespace DebugDraw
} // namespace Trace
} // namespace Luma
#endif
