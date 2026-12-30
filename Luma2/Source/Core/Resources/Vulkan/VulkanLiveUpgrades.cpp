#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string_view>
#include <unordered_map>

#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDetours.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/Vulkan/VulkanOwner.hpp"
#include "Resources/Vulkan/VulkanSetCopies.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Utils/Vulkan/VulkanChain.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"
#include "Utils/Vulkan/VulkanMemory.hpp"

namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
namespace Live {
namespace Vk = Tracking::Vulkan;
using Hooks::Vulkan::DeviceFunctions;

namespace {
constexpr VkImageLayout UNKNOWN = VK_IMAGE_LAYOUT_MAX_ENUM;
constexpr uint64_t FIRST_PRESENTS = 2; // Seen from their start before anything switches
constexpr uint64_t RERECORDED_WITHIN = 8; // Presents. An older command buffer is one the game keeps.
constexpr uint64_t WAIT_PRESENTS = 300; // For what hasn't been used or recorded again until then the game isn't watched any longer
constexpr uint64_t RETIRED_PRESENTS = 8; // Besides the fence, for the game's other queues
constexpr uint64_t WAIT_NS = 2'000'000'000;

constexpr std::string_view NOT_USED = "the game hasn't drawn to it or changed its layout since the change";
constexpr std::string_view PRERECORDED = "the game keeps command buffers from before the change, which it can submit again";
constexpr std::string_view PRERECORDED_SECONDARY = "the game keeps secondary command buffers, which it can run again";
constexpr std::string_view OTHER_QUEUE = "the game presents on another queue than the one it draws on";

// This thread repeats one of the game's creations: Luma's answer as the game's call gets it, without another version of it
thread_local bool replaying = false;

struct Replay
{
   Replay() { replaying = true; }

   ~Replay() { replaying = false; }

   Replay(const Replay&) = delete;
   Replay& operator=(const Replay&) = delete;

   Hooks::Scope::Suspension suspension;
};

struct Form
{
   VkFormat format = VK_FORMAT_UNDEFINED;
   uint32_t width = 0;
   uint32_t height = 0;

   bool operator==(const Form&) const = default;

   bool HasSize(const Form& other) const { return width == other.width && height == other.height; }
};

Form GetForm(const VkImageCreateInfo& info)
{
   return {info.format, info.extent.width, info.extent.height};
}

// Another image in place of the game's
struct Version
{
   VkImage handle = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   uint64_t bytes = 0;
   Form form;
};
} // namespace

struct Image
{
   VkImage game = VK_NULL_HANDLE;
   VkImageCreateInfo info = {}; // The game's
   VkImageCreateInfo edited = {}; // The one its module made of it
   Utils::Vulkan::Arena arena; // Of both
   Form original; // The game's image, as Luma made it
   VkImageAspectFlags aspects = 0;
   uint32_t layers = 1; // Of its subresources: a 3D image has one

   // With DeviceState::mutex. Null versions are the game's image.
   std::string refused; // Why it can't switch, for good
   std::shared_ptr<const Version> current;
   std::shared_ptr<const Version> previous; // For the recordings before `since`
   uint64_t since = 0;

   // With DeviceState::submit_mutex
   bool in_current = true; // Its contents are, not in `previous`
   bool foreign = false; // Another queue uses it
   std::vector<VkImageLayout> layouts; // Of each aspect, mip and layer after what was submitted, empty when none is known
   std::vector<VkImageLayout> described; // The same by its descriptors, UNDEFINED where something else was told too
   Form wanted;
   std::string reason; // Why it hasn't got it yet
   bool failed = false; // It can't, until the next change

   VkImage GetHandle(const std::shared_ptr<const Version>& version) const { return version ? version->handle : game; }

   const Form& GetForm(const std::shared_ptr<const Version>& version) const { return version ? version->form : original; }

   const Form& GetForm() const { return GetForm(current); }

   bool IsBehind() const { return wanted != GetForm(); }

   const std::shared_ptr<const Version>& GetVersion(uint64_t generation) const { return generation >= since ? current : previous; }

   size_t GetIndex(size_t aspect, uint32_t mip, uint32_t layer) const { return (aspect * info.mipLevels + mip) * layers + layer; }

   size_t GetAspectCount() const { return aspects == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT) ? 2 : 1; }

   VkImageAspectFlags GetAspect(size_t index) const
   {
      return GetAspectCount() == 1 ? aspects : VkImageAspectFlags(index == 0 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT);
   }

   size_t GetSubresourceCount() const { return GetAspectCount() * info.mipLevels * layers; }

   // All of them are known, in `layouts` then. An image that stays in GENERAL has no barriers that tell it, and a shader can write to it without a pass: then its
   // descriptors do. One with another layout isn't enough, it can be left from before.
   bool FindLayouts()
   {
      if (layouts.empty())
         return false;
      for (size_t i = 0; i < layouts.size(); i++)
      {
         if (layouts[i] == UNKNOWN && described[i] != VK_IMAGE_LAYOUT_GENERAL)
            return false;
      }
      std::ranges::replace(layouts, UNKNOWN, VK_IMAGE_LAYOUT_GENERAL);
      return true;
   }
};

namespace {
struct View
{
   VkImageView game = VK_NULL_HANDLE;
   std::shared_ptr<Image> image;
   VkImageViewCreateInfo info = {};
   std::optional<VkImageViewUsageCreateInfo> usage;
   uint32_t count = 1; // Times the driver gave the handle out
   std::vector<std::pair<std::shared_ptr<const Version>, VkImageView>> versions;

   VkImageView Find(const std::shared_ptr<const Version>& version) const
   {
      if (!version)
         return game;
      const auto it = std::ranges::find(versions, version, &std::pair<std::shared_ptr<const Version>, VkImageView>::first);
      return it != versions.end() ? it->second : VK_NULL_HANDLE;
   }
};

struct Framebuffer
{
   VkFramebufferCreateInfo info = {};
   std::vector<VkImageView> attachments;
   uint32_t count = 1; // Times the driver gave the handle out
   std::vector<std::pair<std::vector<VkImageView>, VkFramebuffer>> versions; // By their attachments

   VkFramebuffer Find(const std::vector<VkImageView>& used) const
   {
      const auto it = std::ranges::find(versions, used, &std::pair<std::vector<VkImageView>, VkFramebuffer>::first);
      return it != versions.end() ? it->second : VK_NULL_HANDLE;
   }
};

// Not used by new recordings any more
struct Retired
{
   std::shared_ptr<const Version> version;
   std::vector<std::pair<std::shared_ptr<View>, VkImageView>> views; // Still in DeviceState::views: the game's sets can name them
   std::vector<VkFramebuffer> framebuffers;
   VkFence fence = VK_NULL_HANDLE;
   uint64_t present = 0;
};

// A command buffer that copies contents over
struct Sync
{
   VkCommandPool pool = VK_NULL_HANDLE;
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   VkFence fence = VK_NULL_HANDLE;
   bool used = false; // Recorded, and the GPU may not be done with it
   bool submitted = false;
   uint32_t waiters = 0; // Threads that wait for the fence, which has to stay as it is for them
};

struct Move
{
   Image* image = nullptr;
   VkImage from = VK_NULL_HANDLE;
   VkImage to = VK_NULL_HANDLE;
   Form from_form;
   Form to_form;
};

struct Settings
{
   bool on = false;
   bool scales = false;
   uint32_t mode = 0;
   uint64_t rules = 0;

   bool operator==(const Settings&) const = default;
};

Settings GetSettings()
{
   return {Mirrors::AreUpgradesOn(), Scaling::IsEnabled(), uint32_t(Scaling::GetOptions().mode), GetRulesGeneration()};
}

// The game's set with the views of other versions
struct SetCopy
{
   VkDescriptorSet handle = VK_NULL_HANDLE;
   std::shared_ptr<Vk::DescriptorSet::Substitute> copy;
   std::weak_ptr<DeviceState> state;
   const Vk::DescriptorSet* tracked = nullptr; // Its own, in DeviceState::copied_sets

   ~SetCopy();
};

std::atomic<uint32_t> switched_images = 0;
std::atomic<int64_t> switched_bytes = 0;
std::atomic<uint32_t> behind_images = 0;
std::atomic<uint32_t> switch_count = 0;
std::atomic<uint32_t> copy_count = 0;
} // namespace

struct DeviceState
{
   std::shared_ptr<Resources::Vulkan::Owner> owner;
   std::atomic<bool> follows = false; // The game's calls can need another image, or are watched for a switch
   std::atomic<bool> observes = false; // They're watched
   std::atomic<bool> descriptors_in_memory = false;
   std::atomic<uint64_t> generation = 1; // Of the recordings that begin
   std::atomic<uint64_t> presents = 1;
   std::atomic<uint32_t> pending = 0; // Copies the GPU may not be done with

   // Taken inside `submit_mutex` and a descriptor set's
   std::shared_mutex mutex;
   std::unordered_map<uint64_t, std::shared_ptr<Image>> images;
   std::unordered_map<uint64_t, std::shared_ptr<View>> views; // By every version's handle
   std::unordered_map<uint64_t, std::shared_ptr<Framebuffer>> framebuffers;

   std::mutex submit_mutex;
   VkQueue queue = VK_NULL_HANDLE; // The one with graphics the images are used on
   bool goes_back = false; // What the descriptors in memory can name has the game's image again, or is to get it
   std::vector<std::unique_ptr<Sync>> syncs;
   std::set<std::vector<const Image*>> groups; // The images of one pass, null for one that can't switch
   bool switching = false; // Some are to follow a change
   uint64_t requested = 0; // The present it was seen at
   Settings settings;
   std::vector<Retired> retired;

   std::mutex sets_mutex; // Innermost
   std::vector<std::pair<VkDescriptorSet, std::shared_ptr<Vk::DescriptorSet::Substitute>>> dead_sets;
   std::set<const Vk::DescriptorSet*> copied_sets; // Luma's among the tracked ones
};

struct Submission
{
   // An image as it was before the submit, for one the driver refuses
   struct Before
   {
      std::shared_ptr<Image> image;
      std::shared_ptr<const Version> current;
      std::shared_ptr<const Version> previous;
      bool in_current = true;
      std::vector<VkImageLayout> layouts;
      std::vector<VkImageLayout> described;
   };

   DeviceState& state;
   std::vector<Sync*> syncs;
   std::vector<Before> before;
   std::vector<std::pair<Recording*, uint64_t>> begun;

   // Before the image changes, with `submit_mutex` held
   void Keep(const std::shared_ptr<Image>& image)
   {
      if (std::ranges::contains(before, image, &Before::image))
         return;
      std::shared_lock lock(state.mutex);
      before.push_back({image, image->current, image->previous, image->in_current, image->layouts, image->described});
   }
};

namespace {
SetCopy::~SetCopy()
{
   // Under any lock, the tracked sets' too: OnPresent does the rest
   if (const std::shared_ptr<DeviceState> device = state.lock())
   {
      std::scoped_lock lock(device->sets_mutex);
      device->dead_sets.emplace_back(handle, std::move(copy));
      device->copied_sets.erase(tracked);
   }
}

std::shared_ptr<Image> FindImage(DeviceState& state, VkImage image)
{
   std::shared_lock lock(state.mutex);
   const auto it = state.images.find(ToId(image));
   return it != state.images.end() ? it->second : nullptr;
}

std::shared_ptr<View> FindLiveView(DeviceState& state, VkImageView view)
{
   std::shared_lock lock(state.mutex);
   const auto it = view != VK_NULL_HANDLE ? state.views.find(ToId(view)) : state.views.end();
   return it != state.views.end() ? it->second : nullptr;
}

// Of a descriptor. Null as well when the handle is another view's now.
std::shared_ptr<View> FindLiveView(const DeviceDispatch& dispatch, DeviceState& state, const Vk::Descriptor& descriptor)
{
   const std::shared_ptr<View> view = descriptor.image ? FindLiveView(state, descriptor.image->handle) : nullptr;
   return view && dispatch.objects->image_views.Find(descriptor.image->handle) == descriptor.image ? view : nullptr;
}

// ---- Copies of the game's create infos ----

// Null if a structure of the chain isn't known not to matter
const VkImageCreateInfo* CopyInfo(Utils::Vulkan::Arena& arena, const VkImageCreateInfo& info)
{
   VkImageCreateInfo* const copy = arena.Copy(&info, 1);
   copy->pQueueFamilyIndices = info.sharingMode == VK_SHARING_MODE_CONCURRENT ? arena.Copy(info.pQueueFamilyIndices, info.queueFamilyIndexCount) : nullptr;
   copy->queueFamilyIndexCount = copy->pQueueFamilyIndices ? info.queueFamilyIndexCount : 0;
   copy->pNext = nullptr;
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      if (chain->sType == VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_IMAGE_CREATE_INFO_NV || Utils::Vulkan::IsSkippedForImages(chain->sType))
         continue;
      if (chain->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
         return nullptr;
      VkImageFormatListCreateInfo* const list = arena.Copy(reinterpret_cast<const VkImageFormatListCreateInfo*>(chain), 1);
      list->pViewFormats = arena.Copy(list->pViewFormats, list->viewFormatCount);
      list->pNext = copy->pNext;
      copy->pNext = list;
   }
   return copy;
}

// Why Luma can't make another one in its place, empty when it can
std::string_view CheckInfo(const VkImageCreateInfo& info)
{
   if (info.flags & (VK_IMAGE_CREATE_SPARSE_BINDING_BIT | VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT | VK_IMAGE_CREATE_SPARSE_ALIASED_BIT))
      return "it's sparse";
   if (info.flags & VK_IMAGE_CREATE_ALIAS_BIT)
      return "its memory is also another image's";
   if (info.flags & (VK_IMAGE_CREATE_PROTECTED_BIT | VK_IMAGE_CREATE_DISJOINT_BIT))
      return "its memory is protected or in parts";
   if (info.usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT)
      return "the CPU copies to it directly";
   if (info.usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT)
      return "it has no contents outside its passes";
   for (auto* chain = static_cast<const VkBaseInStructure*>(info.pNext); chain; chain = chain->pNext)
   {
      if (chain->sType != VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO && chain->sType != VK_STRUCTURE_TYPE_DEDICATED_ALLOCATION_IMAGE_CREATE_INFO_NV && !Utils::Vulkan::IsSkippedForImages(chain->sType))
         return "it has an extension Luma can't repeat";
   }
   return {};
}

// One the upgrades can be for
bool IsCandidate(const VkImageCreateInfo& info)
{
   constexpr VkImageUsageFlags WRITTEN = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
   return (info.usage & WRITTEN) != 0 && info.tiling == VK_IMAGE_TILING_OPTIMAL;
}

constexpr VkImageUsageFlags COPIED = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

// Why the contents can't go from one to the other and back
std::string_view CheckCopy(const DeviceDispatch& dispatch, const Image& image, const Form& from, const Form& to)
{
   if (image.info.samples != VK_SAMPLE_COUNT_1_BIT)
      return "multisampled images can't be converted or scaled";
   if (from.format != to.format && image.aspects != VK_IMAGE_ASPECT_COLOR_BIT)
      return "depth formats can't be converted";
   constexpr VkFormatFeatureFlags NEEDED = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
   if ((GetFeatures(dispatch, from.format) & GetFeatures(dispatch, to.format) & NEEDED) != NEEDED)
      return "the device can't convert its contents";
   return {};
}

// ---- Versions ----

void CountVersion(int32_t count, uint64_t bytes)
{
   const int64_t change = count * int64_t(bytes);
   Mirrors::CountMirror(count, change);
   switched_images += count;
   switched_bytes += change;
}

void DestroyVersion(const DeviceDispatch& dispatch, const Version& version)
{
   {
      Replay replay;
      Hooks::Vulkan::DetourDestroyImage(dispatch.device, version.handle, nullptr);
   }
   Hooks::Scope::Guard scope;
   dispatch.functions.FreeMemory(dispatch.device, version.memory, nullptr);
   CountVersion(-1, version.bytes);
}

// The image the game would get now. Null, with the reason in the image, if it isn't the wanted one.
std::shared_ptr<const Version> MakeVersion(const DeviceDispatch& dispatch, DeviceState& state, Image& image)
{
   VkImage handle = VK_NULL_HANDLE;
   {
      Replay replay;
      if (Hooks::Vulkan::DetourCreateImage(dispatch.device, &image.info, nullptr, &handle) != VK_SUCCESS)
      {
         image.reason = "the driver refuses another one";
         return nullptr;
      }
   }
   const auto fail = [&](std::string_view reason) {
      image.reason = reason;
      Replay replay;
      Hooks::Vulkan::DetourDestroyImage(dispatch.device, handle, nullptr);
      return nullptr;
   };
   const std::shared_ptr<const Vk::Image> made = dispatch.objects->images.Find(handle);
   if (!made || Form{made->format, made->extent.width, made->extent.height} != image.wanted || (made->usage & COPIED) != COPIED)
      return fail("the driver doesn't make it in the new format and size");
   Hooks::Scope::Guard scope;
   VkMemoryRequirements requirements = {};
   dispatch.functions.GetImageMemoryRequirements(dispatch.device, handle, &requirements);
   VkDeviceMemory memory = VK_NULL_HANDLE;
   const VkResult allocated = Utils::Vulkan::AllocateMemory(state.owner->GetMemoryProperties(), requirements.size, requirements.memoryTypeBits, {VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT}, [&](uint32_t type) {
      const VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = requirements.size, .memoryTypeIndex = type};
      return dispatch.functions.AllocateMemory(dispatch.device, &info, nullptr, &memory);
   });
   if (allocated != VK_SUCCESS)
      return fail("the device has no memory for another one");
   if (dispatch.functions.BindImageMemory(dispatch.device, handle, memory, 0) != VK_SUCCESS)
   {
      dispatch.functions.FreeMemory(dispatch.device, memory, nullptr);
      return fail("the device has no memory for another one");
   }
   CountVersion(1, requirements.size);
   return std::make_shared<const Version>(handle, memory, requirements.size, image.wanted);
}

VkImageView MakeView(const DeviceDispatch& dispatch, const View& view, const Version& version)
{
   VkImageViewCreateInfo info = view.info;
   info.image = version.handle;
   info.pNext = view.usage ? &*view.usage : nullptr;
   VkImageView made = VK_NULL_HANDLE;
   Replay replay;
   if (Hooks::Vulkan::DetourCreateImageView(dispatch.device, &info, nullptr, &made) != VK_SUCCESS)
      return VK_NULL_HANDLE;
   Mirrors::CountView(1);
   return made;
}

void DestroyView(const DeviceDispatch& dispatch, VkImageView view)
{
   Replay replay;
   Hooks::Vulkan::DetourDestroyImageView(dispatch.device, view, nullptr);
   Mirrors::CountView(-1);
}

void DestroyFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer)
{
   Replay replay;
   Hooks::Vulkan::DetourDestroyFramebuffer(dispatch.device, framebuffer, nullptr);
}

// The views the image's versions still lack. `mutex` is locked. False if the driver has no memory for one.
bool AddViews(const DeviceDispatch& dispatch, DeviceState& state, const std::shared_ptr<View>& view)
{
   for (const std::shared_ptr<const Version>& version : {view->image->current, view->image->previous})
   {
      if (!version || view->Find(version) != VK_NULL_HANDLE)
         continue;
      const VkImageView made = MakeView(dispatch, *view, *version);
      if (made == VK_NULL_HANDLE)
         return false;
      view->versions.emplace_back(version, made);
      state.views[ToId(made)] = view;
   }
   return true;
}

// The game's in place of one of `generation`'s. `pass`: the one it's used with, the one it was made with may be gone.
VkFramebuffer GetFramebuffer(const DeviceDispatch& dispatch, DeviceState& state, VkFramebuffer game, VkRenderPass pass, uint64_t generation, std::vector<VkImageView>* used)
{
   std::shared_ptr<Framebuffer> framebuffer;
   std::vector<VkImageView> attachments;
   {
      std::shared_lock lock(state.mutex);
      const auto it = state.framebuffers.find(ToId(game));
      if (it == state.framebuffers.end())
         return game;
      framebuffer = it->second;
      attachments = framebuffer->attachments;
      if (used)
         *used = attachments;
      for (VkImageView& attachment : attachments)
      {
         const auto view = state.views.find(ToId(attachment));
         if (view == state.views.end())
            continue;
         if (const VkImageView found = view->second->Find(view->second->image->GetVersion(generation)); found != VK_NULL_HANDLE)
            attachment = found;
      }
      if (attachments == framebuffer->attachments)
         return game;
      if (const VkFramebuffer made = framebuffer->Find(attachments); made != VK_NULL_HANDLE)
         return made;
   }
   VkFramebufferCreateInfo info = framebuffer->info;
   info.renderPass = pass;
   info.pAttachments = attachments.data();
   VkFramebuffer made = VK_NULL_HANDLE;
   {
      Replay replay;
      if (Hooks::Vulkan::DetourCreateFramebuffer(dispatch.device, &info, nullptr, &made) != VK_SUCCESS)
      {
         LogOnce(*dispatch.upgrades, "the driver has no framebuffer for a pass's new images, it draws to the ones before");
         return game;
      }
   }
   std::unique_lock lock(state.mutex);
   if (const VkFramebuffer found = framebuffer->Find(attachments); found != VK_NULL_HANDLE)
   {
      // Another thread was faster
      lock.unlock();
      DestroyFramebuffer(dispatch, made);
      return found;
   }
   framebuffer->versions.emplace_back(std::move(attachments), made);
   return made;
}

// ---- Copies of the contents. `submit_mutex` is locked. ----

// Those the GPU is done with can be used again
void Collect(const DeviceDispatch& dispatch, DeviceState& state)
{
   for (const std::unique_ptr<Sync>& sync : state.syncs)
   {
      if (!sync->used || !sync->submitted || sync->waiters != 0 || dispatch.functions.GetFenceStatus(dispatch.device, sync->fence) != VK_SUCCESS)
         continue;
      dispatch.functions.ResetFences(dispatch.device, 1, &sync->fence);
      sync->used = sync->submitted = false;
      state.pending--;
   }
}

void Destroy(const DeviceDispatch& dispatch, const Sync& sync)
{
   dispatch.functions.DestroyFence(dispatch.device, sync.fence, nullptr);
   dispatch.functions.DestroyCommandPool(dispatch.device, sync.pool, nullptr);
}

// A free one, begun. Null if there is no memory.
Sync* BeginSync(const DeviceDispatch& dispatch, DeviceState& state)
{
   Hooks::Scope::Guard scope;
   Collect(dispatch, state);
   auto it = std::ranges::find(state.syncs, false, &Sync::used);
   if (it == state.syncs.end())
   {
      auto made = std::make_unique<Sync>();
      const VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      if (Hooks::Vulkan::CreateCommandBuffer(dispatch, Hooks::Vulkan::FindQueueFamily(state.queue), made->pool, made->command_buffer) != VK_SUCCESS ||
         dispatch.functions.CreateFence(dispatch.device, &fence, nullptr, &made->fence) != VK_SUCCESS)
      {
         dispatch.functions.DestroyCommandPool(dispatch.device, made->pool, nullptr);
         return nullptr;
      }
      state.syncs.push_back(std::move(made));
      it = std::prev(state.syncs.end());
   }
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   if (dispatch.functions.BeginCommandBuffer((*it)->command_buffer, &begin) != VK_SUCCESS)
      return nullptr;
   (*it)->used = true;
   state.pending++;
   return it->get();
}

// After the queue took it
void OnSubmitted(const DeviceDispatch& dispatch, VkQueue queue, Sync& sync)
{
   const Hooks::Vulkan::QueueCall call(dispatch, queue);
   // Without its fence it's never used again
   sync.submitted = dispatch.functions.QueueSubmit(queue, 0, nullptr, sync.fence) == VK_SUCCESS;
}

Move MakeMove(Image& image, const std::shared_ptr<const Version>& from, const std::shared_ptr<const Version>& to)
{
   return {.image = &image, .from = image.GetHandle(from), .to = image.GetHandle(to), .from_form = image.GetForm(from), .to_form = image.GetForm(to)};
}

// Both images of a move are left in the layouts the game has them in
void RecordMoves(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const Move> moves)
{
   // They were all known when it switched
   for (const Move& move : moves)
   {
      if (move.image->FindLayouts())
         continue;
      LogOnce(*dispatch.upgrades, "a pass left an image that was made again in a layout Luma doesn't know, its contents aren't copied");
      move.image->layouts.resize(move.image->GetSubresourceCount(), UNKNOWN);
   }
   std::vector<VkImageMemoryBarrier> before, after;
   const auto add = [&](VkImage image, const VkImageSubresourceRange& range, VkImageLayout game, bool source) {
      const VkImageLayout copied = source ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      const VkAccessFlags access = source ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
      VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = access,
         .oldLayout = source ? game : VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = copied,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image,
         .subresourceRange = range};
      before.push_back(barrier);
      barrier.srcAccessMask = access;
      barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
      barrier.oldLayout = copied;
      barrier.newLayout = game;
      after.push_back(barrier);
   };
   const auto is_empty = [](VkImageLayout layout) { return layout == VK_IMAGE_LAYOUT_UNDEFINED || layout == VK_IMAGE_LAYOUT_PREINITIALIZED || layout == UNKNOWN; };
   for (const Move& move : moves)
   {
      const Image& image = *move.image;
      const size_t aspects = image.GetAspectCount();
      for (uint32_t mip = 0; mip < image.info.mipLevels; mip++)
      {
         for (uint32_t layer = 0; layer < image.layers; layer++)
         {
            // The aspects of one layout together: the device may not let them have their own
            const bool alike = aspects == 1 || image.layouts[image.GetIndex(0, mip, layer)] == image.layouts[image.GetIndex(1, mip, layer)];
            for (size_t aspect = 0; aspect < (alike ? 1 : aspects); aspect++)
            {
               const VkImageLayout layout = image.layouts[image.GetIndex(aspect, mip, layer)];
               if (is_empty(layout))
                  continue;
               const VkImageSubresourceRange range = {alike ? image.aspects : image.GetAspect(aspect), mip, 1, layer, 1};
               add(move.from, range, layout, true);
               add(move.to, range, layout, false);
            }
         }
      }
   }
   const auto wait = [&](VkPipelineStageFlags from, VkPipelineStageFlags to, const std::vector<VkImageMemoryBarrier>& barriers) {
      if (!barriers.empty())
         dispatch.functions.CmdPipelineBarrier(command_buffer, from, to, 0, 0, nullptr, 0, nullptr, uint32_t(barriers.size()), barriers.data());
   };
   wait(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, before);
   for (const Move& move : moves)
   {
      const Image& image = *move.image;
      const bool filters = !move.from_form.HasSize(move.to_form) && image.aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
         (GetFeatures(dispatch, move.from_form.format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT);
      std::vector<VkImageBlit> regions;
      for (size_t aspect = 0; aspect < image.GetAspectCount(); aspect++)
      {
         for (uint32_t mip = 0; mip < image.info.mipLevels; mip++)
         {
            const auto get_end = [&](const Form& form) {
               return VkOffset3D{int32_t(GetMipSize(form.width, mip)), int32_t(GetMipSize(form.height, mip)), int32_t(GetMipSize(image.info.extent.depth, mip))};
            };
            for (uint32_t layer = 0; layer < image.layers; layer++)
            {
               if (is_empty(image.layouts[image.GetIndex(aspect, mip, layer)]))
                  continue;
               const VkImageSubresourceLayers layers = {image.GetAspect(aspect), mip, layer, 1};
               regions.push_back({.srcSubresource = layers, .srcOffsets = {{}, get_end(move.from_form)}, .dstSubresource = layers, .dstOffsets = {{}, get_end(move.to_form)}});
            }
         }
      }
      if (regions.empty())
         continue;
      copy_count++;
      dispatch.functions.CmdBlitImage(command_buffer, move.from, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, move.to, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(regions.size()), regions.data(),
         filters ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
   }
   wait(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, after);
}

// ---- What the game's calls tell ----

VkImageSubresourceRange Clamp(const Image& image, VkImageSubresourceRange range)
{
   range.baseMipLevel = std::min(range.baseMipLevel, image.info.mipLevels);
   range.levelCount = std::min(range.levelCount, image.info.mipLevels - range.baseMipLevel);
   // A 3D image's layers are depth slices
   if (image.info.imageType == VK_IMAGE_TYPE_3D)
   {
      range.baseArrayLayer = 0;
      range.layerCount = 1;
   }
   range.baseArrayLayer = std::min(range.baseArrayLayer, image.layers);
   range.layerCount = std::min(range.layerCount, image.layers - range.baseArrayLayer);
   return range;
}

// `is_described`: by a descriptor, not by what the commands do
void Apply(const Recording::Layout& change, bool is_described)
{
   Image& image = *change.image;
   // `described` may still be empty with an image made while the game was watched
   image.layouts.resize(image.GetSubresourceCount(), UNKNOWN);
   image.described.resize(image.GetSubresourceCount(), UNKNOWN);
   const VkImageSubresourceRange range = Clamp(image, change.range);
   for (size_t aspect = 0; aspect < image.GetAspectCount(); aspect++)
   {
      // A view's of a depth format that names no aspect Luma tells apart is of all
      if (image.GetAspectCount() > 1 && !(range.aspectMask & image.GetAspect(aspect)))
         continue;
      for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; mip++)
      {
         for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; layer++)
         {
            const size_t index = image.GetIndex(aspect, mip, layer);
            VkImageLayout& described = image.described[index];
            if (!is_described)
               image.layouts[index] = change.layout;
            if (is_described && described == UNKNOWN)
               described = change.layout;
            else if (described != change.layout && (is_described || change.layout != VK_IMAGE_LAYOUT_GENERAL))
               described = VK_IMAGE_LAYOUT_UNDEFINED;
         }
      }
   }
}

DeviceState* GetFollowing(const DeviceDispatch& dispatch)
{
   return dispatch.live_upgrades && dispatch.live_upgrades->follows.load(std::memory_order_acquire) ? dispatch.live_upgrades.get() : nullptr;
}

Recording* FindLiveRecording(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   Vulkan::Recording* const recording = dispatch.live_upgrades ? FindRecording(*dispatch.upgrades, command_buffer) : nullptr;
   return recording ? &recording->live : nullptr;
}

// ---- The switch, in a present. `submit_mutex` is locked. ----

std::vector<std::shared_ptr<Image>> GetImages(DeviceState& state)
{
   std::shared_lock lock(state.mutex);
   std::vector<std::shared_ptr<Image>> images;
   images.reserve(state.images.size());
   for (const auto& [handle, image] : state.images)
      images.push_back(image);
   return images;
}

bool HasVersions(DeviceState& state)
{
   std::shared_lock lock(state.mutex);
   return std::ranges::any_of(state.images, [](const auto& entry) { return entry.second->current || entry.second->previous; });
}

void Watch(DeviceState& state, bool watches)
{
   state.observes.store(watches, std::memory_order_release);
   state.follows.store(watches || HasVersions(state) || !state.retired.empty(), std::memory_order_release);
}

constexpr VkImageUsageFlags DESCRIBED = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;

// The settings changed: finds the images that would be made otherwise now
void Request(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, uint64_t now)
{
   const bool watched = state.observes.load(std::memory_order_relaxed);
   // Another queue may have been the first to use one of them
   if (!watched)
      state.queue = Hooks::Vulkan::LacksGraphics(dispatch, queue) ? VK_NULL_HANDLE : queue;
   uint32_t count = 0;
   for (const std::shared_ptr<Image>& image : GetImages(state))
   {
      image->wanted = GetForm(ImageRequest(dispatch, image->edited).Get());
      // The descriptors in memory name the game's
      if (state.goes_back && image->current && (image->info.usage & DESCRIBED))
         image->wanted = image->original;
      image->failed = false;
      image->foreign = false;
      image->reason.clear();
      count += image->IsBehind() ? 1 : 0;
      // Nothing told them meanwhile
      if (!watched)
      {
         image->layouts.clear();
         image->described.clear();
      }
   }
   if (!watched)
      state.groups.clear();
   state.switching = count != 0;
   state.requested = now;
   if (count != 0)
   {
      Log::Info("Upgrades: the settings changed, {} images are to follow them", count);
      Watch(state, true);
   }
   behind_images = count;
   Mirrors::SetImagesBehind(count);
}

struct Recordings
{
   bool blind = false; // Some began before the change
   bool old = false; // Some use the versions before the last switch
   bool secondary = false; // The game may run some in the primary ones to come
   bool kept_secondary = false; // Some for longer than a few frames
};

Recordings FindRecordings(const DeviceDispatch& dispatch, DeviceState& state, uint64_t now)
{
   Recordings found;
   const uint64_t generation = state.generation.load(std::memory_order_relaxed);
   std::shared_lock lock(dispatch.upgrades->recordings_mutex);
   for (const auto& [handle, recording] : dispatch.upgrades->recordings)
   {
      const Recording& live = recording->live;
      const uint64_t begun = live.begun.load(std::memory_order_acquire);
      if (begun == 0)
         continue;
      found.old |= live.generation.load(std::memory_order_relaxed) < generation;
      found.blind |= !live.observed.load(std::memory_order_relaxed);
      found.secondary |= live.secondary;
      found.kept_secondary |= live.secondary && now - begun > RERECORDED_WITHIN;
   }
   return found;
}

// The images whose views are in sets that can't be bound as copies
std::set<const Image*> FindFixedImages(const DeviceDispatch& dispatch, DeviceState& state)
{
   std::set<const Image*> fixed;
   for (const std::shared_ptr<Vk::DescriptorSet>& set : dispatch.objects->sets.GetAll())
   {
      std::scoped_lock lock(set->mutex);
      if (set->layout && set->layout->copy != VK_NULL_HANDLE)
         continue;
      for (const auto& [slot, descriptors] : set->GetBindings(*dispatch.objects))
      {
         for (const Vk::Descriptor& descriptor : descriptors)
         {
            if (const std::shared_ptr<View> view = FindLiveView(dispatch, state, descriptor))
               fixed.insert(view->image.get());
         }
      }
   }
   return fixed;
}

// Of the game's size in the one the image has then
Math::float2 GetScale(const Image& image, const Form& form)
{
   return {float(form.width) / float(image.info.extent.width), float(form.height) / float(image.info.extent.height)};
}

// A pass's images have one size: adds those of `images` that would get another one than the others of theirs to `kept`, with the reason. Those in it
// stay as they are.
void KeepGroups(const DeviceState& state, std::span<const std::shared_ptr<Image>> images, std::set<const Image*>& kept)
{
   for (bool changed = true; std::exchange(changed, false);)
   {
      for (const std::vector<const Image*>& group : state.groups)
      {
         for (const std::shared_ptr<Image>& image : images)
         {
            if (image->wanted.HasSize(image->GetForm()) || !std::ranges::contains(group, image.get()) || kept.contains(image.get()))
               continue;
            const Math::float2 scale = GetScale(*image, image->wanted);
            // Null for one Luma doesn't know, which has the game's size
            const auto fits = [&](const Image* other) {
               const Math::float2 found = other ? GetScale(*other, kept.contains(other) ? other->GetForm() : other->wanted) : UNSCALED;
               return std::abs(scale.x - found.x) <= 0.02f * found.x && std::abs(scale.y - found.y) <= 0.02f * found.y;
            };
            if (std::ranges::all_of(group, fits))
               continue;
            image->reason = "it's drawn to together with one that keeps its size";
            kept.insert(image.get());
            changed = true;
         }
      }
   }
}

// The images that can switch now. The others have the reason.
std::vector<std::shared_ptr<Image>> FindReady(const DeviceDispatch& dispatch, DeviceState& state)
{
   std::vector<std::shared_ptr<Image>> ready;
   std::set<const Image*> kept; // Those that don't get their new size
   const std::set<const Image*> fixed = FindFixedImages(dispatch, state);
   for (const std::shared_ptr<Image>& image : GetImages(state))
   {
      if (!image->IsBehind())
         continue;
      if (!image->failed)
      {
         {
            std::shared_lock lock(state.mutex);
            image->reason = image->refused;
         }
         if (image->reason.empty())
            image->reason = CheckCopy(dispatch, *image, image->GetForm(), image->wanted);
         if (image->reason.empty() && image->foreign)
            image->reason = "the game uses it on another queue too";
         if (image->reason.empty() && image->wanted != image->original && (image->info.usage & DESCRIBED) && state.descriptors_in_memory.load(std::memory_order_relaxed))
            image->reason = "the game writes its descriptors to memory itself (descriptor buffers or heaps), where they can't be changed";
         if (image->reason.empty() && fixed.contains(image.get()))
            image->reason = "it's in a descriptor set that can't be copied (update after bind, or a layout Luma doesn't know)";
         if (image->reason.empty() && !image->FindLayouts())
            image->reason = NOT_USED;
      }
      if (image->reason.empty())
         ready.push_back(image);
      else if (!image->wanted.HasSize(image->GetForm()))
         kept.insert(image.get());
   }
   KeepGroups(state, ready, kept);
   std::erase_if(ready, [&](const std::shared_ptr<Image>& image) { return kept.contains(image.get()); });
   return ready;
}

bool SubmitMoves(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, std::span<const Move> moves)
{
   Sync* const sync = BeginSync(dispatch, state);
   if (!sync)
      return false;
   Hooks::Scope::Guard scope;
   RecordMoves(dispatch, sync->command_buffer, moves);
   const VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &sync->command_buffer};
   const Hooks::Vulkan::QueueCall call(dispatch, queue);
   sync->submitted = dispatch.functions.EndCommandBuffer(sync->command_buffer) == VK_SUCCESS && dispatch.functions.QueueSubmit(queue, 1, &submit, sync->fence) == VK_SUCCESS;
   if (!sync->submitted)
   {
      sync->used = false;
      state.pending--;
   }
   return sync->submitted;
}

void Switch(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, std::vector<std::shared_ptr<Image>> ready)
{
   struct Made
   {
      std::shared_ptr<Image> image;
      std::shared_ptr<const Version> version;
      std::vector<std::pair<std::shared_ptr<View>, VkImageView>> views;
   };

   std::vector<Made> made;
   const auto discard = [&](Made& failed) {
      for (const auto& [view, handle] : failed.views)
         DestroyView(dispatch, handle);
      if (failed.version)
         DestroyVersion(dispatch, *failed.version);
      failed.image->failed = true;
   };
   for (const std::shared_ptr<Image>& image : ready)
   {
      Made one = {.image = image};
      if (image->wanted != image->original)
      {
         one.version = MakeVersion(dispatch, state, *image);
         if (!one.version)
         {
            image->failed = true;
            continue;
         }
         std::vector<std::shared_ptr<View>> views;
         {
            std::shared_lock lock(state.mutex);
            for (const auto& [handle, view] : state.views)
            {
               if (view->image == image && ToId(view->game) == handle)
                  views.push_back(view);
            }
         }
         for (const std::shared_ptr<View>& view : views)
         {
            const VkImageView handle = MakeView(dispatch, *view, *one.version);
            if (handle == VK_NULL_HANDLE)
               break;
            one.views.emplace_back(view, handle);
         }
         if (one.views.size() != views.size())
         {
            image->reason = "the driver has no memory for another one's views";
            discard(one);
            continue;
         }
      }
      made.push_back(std::move(one));
   }
   // Those drawn to with one that failed
   std::set<const Image*> kept;
   for (const std::shared_ptr<Image>& image : ready)
   {
      if (image->failed && !image->wanted.HasSize(image->GetForm()))
         kept.insert(image.get());
   }
   if (!kept.empty())
   {
      KeepGroups(state, ready, kept);
      std::erase_if(made, [&](Made& one) {
         if (!kept.contains(one.image.get()))
            return false;
         discard(one);
         return true;
      });
   }
   if (made.empty())
      return;

   std::vector<Move> moves;
   for (const Made& one : made)
      moves.push_back(MakeMove(*one.image, one.image->current, one.version));
   if (!SubmitMoves(dispatch, state, queue, moves))
   {
      for (Made& one : made)
      {
         one.image->reason = "its contents couldn't be copied";
         discard(one);
      }
      return;
   }

   uint64_t bytes = 0;
   {
      std::unique_lock lock(state.mutex);
      const uint64_t generation = state.generation.load(std::memory_order_relaxed) + 1;
      for (Made& one : made)
      {
         Image& image = *one.image;
         image.previous = std::exchange(image.current, one.version);
         image.since = generation;
         image.in_current = true;
         bytes += one.version ? one.version->bytes : 0;
         for (const auto& [view, handle] : one.views)
         {
            // The game destroyed it meanwhile
            const auto known = state.views.find(ToId(view->game));
            if (known == state.views.end() || known->second != view)
            {
               DestroyView(dispatch, handle);
               continue;
            }
            view->versions.emplace_back(one.version, handle);
            state.views[ToId(handle)] = view;
         }
      }
      // Those the game made meanwhile
      std::vector<std::shared_ptr<View>> views;
      for (const auto& [handle, view] : state.views)
      {
         if (ToId(view->game) == handle && view->image->since == generation)
            views.push_back(view);
      }
      for (const std::shared_ptr<View>& view : views)
         AddViews(dispatch, state, view);
      state.generation.store(generation, std::memory_order_release);
   }
   switch_count++;
   Log::Info("Upgrades: {} images follow the settings, {:.1f} MB are new", made.size(), double(bytes) / double(1 << 20));
}

// Nothing uses the versions before the last switch any more
void Retire(const DeviceDispatch& dispatch, DeviceState& state, VkQueue queue, uint64_t now)
{
   // The last command buffer with them left its contents there, and no other has followed yet
   std::vector<Move> moves;
   {
      std::shared_lock lock(state.mutex);
      for (const auto& [handle, image] : state.images)
      {
         if (!image->in_current && image->current != image->previous)
            moves.push_back(MakeMove(*image, image->previous, image->current));
      }
   }
   if (!moves.empty())
   {
      if (!SubmitMoves(dispatch, state, queue, moves))
         return;
      for (const Move& move : moves)
         move.image->in_current = true;
   }
   std::vector<Retired> retired;
   {
      std::unique_lock lock(state.mutex);
      for (const auto& [handle, image] : state.images)
      {
         const std::shared_ptr<const Version> version = std::exchange(image->previous, image->current);
         if (!version || version == image->current)
            continue;
         Retired& old = retired.emplace_back(version);
         old.present = now;
         for (const auto& [view_handle, view] : state.views)
         {
            const auto made = ToId(view->game) == view_handle ? std::ranges::find(view->versions, version, &std::pair<std::shared_ptr<const Version>, VkImageView>::first) : view->versions.end();
            if (made == view->versions.end())
               continue;
            old.views.emplace_back(view, made->second);
            view->versions.erase(made);
         }
         for (const auto& [framebuffer_handle, framebuffer] : state.framebuffers)
         {
            std::erase_if(framebuffer->versions, [&](const auto& made) {
               if (std::ranges::none_of(made.first, [&](VkImageView view) { return std::ranges::contains(old.views, view, &std::pair<std::shared_ptr<View>, VkImageView>::second); }))
                  return false;
               old.framebuffers.push_back(made.second);
               return true;
            });
         }
      }
   }
   Hooks::Scope::Guard scope;
   for (Retired& old : retired)
   {
      const VkFenceCreateInfo info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      const Hooks::Vulkan::QueueCall call(dispatch, queue);
      if (dispatch.functions.CreateFence(dispatch.device, &info, nullptr, &old.fence) == VK_SUCCESS && dispatch.functions.QueueSubmit(queue, 0, nullptr, old.fence) != VK_SUCCESS)
      {
         dispatch.functions.DestroyFence(dispatch.device, old.fence, nullptr);
         old.fence = VK_NULL_HANDLE;
      }
      state.retired.push_back(std::move(old));
   }
}

// The views the game's sets have: one it wrote between two switches has those of then, and is bound as a copy since
std::set<VkImageView> FindDescribedViews(const DeviceDispatch& dispatch, DeviceState& state)
{
   std::set<VkImageView> views;
   for (const std::shared_ptr<Vk::DescriptorSet>& set : dispatch.objects->sets.GetAll())
   {
      {
         std::scoped_lock lock(state.sets_mutex);
         if (state.copied_sets.contains(set.get()))
            continue;
      }
      std::scoped_lock lock(set->mutex);
      for (const auto& [slot, descriptors] : set->GetBindings(*dispatch.objects))
      {
         for (const Vk::Descriptor& descriptor : descriptors)
         {
            if (descriptor.image)
               views.insert(descriptor.image->handle);
         }
      }
   }
   return views;
}

void DestroyRetired(const DeviceDispatch& dispatch, DeviceState& state, uint64_t now)
{
   std::optional<std::set<VkImageView>> described;
   const size_t destroyed = std::erase_if(state.retired, [&](const Retired& old) {
      // One without a fence stays until the device goes
      if (now == old.present || (now - old.present) % RETIRED_PRESENTS != 0 || old.fence == VK_NULL_HANDLE || dispatch.functions.GetFenceStatus(dispatch.device, old.fence) != VK_SUCCESS)
         return false;
      if (!described)
         described = FindDescribedViews(dispatch, state);
      {
         std::unique_lock lock(state.mutex);
         const auto is_needed = [&](const std::pair<std::shared_ptr<View>, VkImageView>& view) {
            const auto game = state.views.find(ToId(view.first->game));
            return game != state.views.end() && game->second == view.first && described->contains(view.second);
         };
         if (std::ranges::any_of(old.views, is_needed))
            return false;
         for (const auto& [view, handle] : old.views)
            state.views.erase(ToId(handle));
      }
      for (const VkFramebuffer framebuffer : old.framebuffers)
         DestroyFramebuffer(dispatch, framebuffer);
      for (const auto& [view, handle] : old.views)
         DestroyView(dispatch, handle);
      DestroyVersion(dispatch, *old.version);
      dispatch.functions.DestroyFence(dispatch.device, old.fence, nullptr);
      return true;
   });
   if (destroyed != 0 && !state.observes.load(std::memory_order_relaxed))
      Watch(state, false);
}

void DestroySets(const DeviceDispatch& dispatch, DeviceState& state)
{
   std::vector<std::pair<VkDescriptorSet, std::shared_ptr<Vk::DescriptorSet::Substitute>>> dead;
   {
      std::scoped_lock lock(state.sets_mutex);
      dead.swap(state.dead_sets);
   }
   // Before its pool goes: another set can get the handle then
   for (const auto& [handle, copy] : dead)
      dispatch.objects->sets.Remove(handle);
}

// Ends the wait: what is left keeps what it has
void Finish(DeviceState& state)
{
   std::map<std::string_view, uint32_t> reasons;
   const std::vector<std::shared_ptr<Image>> images = GetImages(state);
   for (const std::shared_ptr<Image>& image : images)
   {
      if (image->IsBehind())
         reasons[image->reason]++;
   }
   for (const auto& [reason, count] : reasons)
      Log::Info("Upgrades: {} images keep their format or size until the game makes them again, {}", count, reason);
   state.switching = false;
}
} // namespace

// ---- Devices ----

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   if (!dispatch || !dispatch->objects || !HasUpgrades(*dispatch))
      return;
   auto state = std::make_shared<DeviceState>();
   state->owner = std::make_shared<Resources::Vulkan::Owner>(*dispatch);
   state->settings = GetSettings();
   dispatch->live_upgrades = std::move(state);
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (!dispatch.live_upgrades)
      return;
   // The game is done with everything. Its objects' tables go with the device.
   DeviceState& state = *dispatch.live_upgrades;
   state.follows = state.observes = false;
   const DeviceFunctions& functions = dispatch.functions;
   std::scoped_lock submit_lock(state.submit_mutex);
   for (const std::unique_ptr<Sync>& sync : state.syncs)
   {
      if (sync->submitted)
         functions.WaitForFences(dispatch.device, 1, &sync->fence, VK_TRUE, WAIT_NS);
      Destroy(dispatch, *sync);
   }
   state.syncs.clear();
   DestroySets(dispatch, state);
   std::unique_lock lock(state.mutex);
   const auto destroy = [&](const Version& version) {
      functions.DestroyImage(dispatch.device, version.handle, nullptr);
      functions.FreeMemory(dispatch.device, version.memory, nullptr);
      CountVersion(-1, version.bytes);
   };
   for (const Retired& old : state.retired)
   {
      for (const VkFramebuffer framebuffer : old.framebuffers)
         functions.DestroyFramebuffer(dispatch.device, framebuffer, nullptr);
      for (const auto& [view, made] : old.views)
      {
         state.views.erase(ToId(made));
         functions.DestroyImageView(dispatch.device, made, nullptr);
      }
      if (old.fence != VK_NULL_HANDLE)
      {
         functions.WaitForFences(dispatch.device, 1, &old.fence, VK_TRUE, WAIT_NS);
         functions.DestroyFence(dispatch.device, old.fence, nullptr);
      }
      destroy(*old.version);
   }
   state.retired.clear();
   for (const auto& [handle, framebuffer] : state.framebuffers)
   {
      for (const auto& [attachments, made] : framebuffer->versions)
         functions.DestroyFramebuffer(dispatch.device, made, nullptr);
   }
   for (const auto& [handle, view] : state.views)
   {
      if (ToId(view->game) != handle)
         functions.DestroyImageView(dispatch.device, VkImageView(handle), nullptr);
   }
   for (const auto& [handle, image] : state.images)
   {
      if (image->current)
         destroy(*image->current);
      if (image->previous && image->previous != image->current)
         destroy(*image->previous);
   }
   state.framebuffers.clear();
   state.views.clear();
   state.images.clear();
   behind_images = 0;
   Mirrors::SetImagesBehind(0);
   lock.unlock();
   state.owner->ReleaseAll();
}

std::shared_ptr<Resources::Vulkan::Owner> GetOwner(const DeviceDispatch& dispatch)
{
   return dispatch.live_upgrades ? dispatch.live_upgrades->owner : nullptr;
}

Stats GetStats()
{
   return {switched_images, uint64_t(std::max<int64_t>(switched_bytes, 0)), behind_images, switch_count, copy_count};
}

std::vector<Info> GetInfos()
{
   std::vector<Info> infos;
   for (const std::shared_ptr<DeviceDispatch>& dispatch : Hooks::Vulkan::GetDevices())
   {
      if (!dispatch->live_upgrades)
         continue;
      DeviceState& state = *dispatch->live_upgrades;
      std::scoped_lock lock(state.submit_mutex);
      for (const std::shared_ptr<Image>& image : GetImages(state))
      {
         const bool is_behind = image->IsBehind();
         if (!image->current && !is_behind)
            continue;
         const Form form = image->GetForm();
         infos.push_back({.game = std::format("0x{:X}", ToId(image->game)),
            .current = std::format("0x{:X}", ToId(image->GetHandle(image->current))),
            .game_format = image->info.format,
            .format = form.format,
            .game_size = {image->info.extent.width, image->info.extent.height},
            .size = {form.width, form.height},
            .reason = is_behind ? image->reason : std::string()});
      }
   }
   return infos;
}

// ---- The game's objects ----

bool IsRepeating()
{
   return replaying;
}

VkImageCreateInfo GetCopyableInfo(const DeviceDispatch& dispatch, const VkImageCreateInfo& info)
{
   VkImageCreateInfo copyable = info;
   if (!dispatch.live_upgrades || !IsCandidate(info) || !CheckInfo(info).empty())
      return copyable;
   copyable.usage |= COPIED;
   return copyable.usage != info.usage && IsImageSupported(dispatch, copyable) ? copyable : info;
}

void AddImage(const DeviceDispatch& dispatch, VkImage image, const VkImageCreateInfo& game, const VkImageCreateInfo& edited, const VkImageCreateInfo& used)
{
   if (!dispatch.live_upgrades || replaying || !IsCandidate(edited))
      return;
   DeviceState& state = *dispatch.live_upgrades;
   const auto added = std::make_shared<Image>();
   added->game = image;
   added->info = game;
   added->edited = edited;
   added->original = GetForm(used);
   added->wanted = added->original;
   added->aspects = Utils::Format::Vulkan::GetAspects(game.format);
   added->layers = game.imageType == VK_IMAGE_TYPE_3D ? 1 : game.arrayLayers;
   added->refused = CheckInfo(edited);
   const VkImageCreateInfo* const info = CopyInfo(added->arena, game);
   const VkImageCreateInfo* const edited_info = CopyInfo(added->arena, edited);
   if (info && edited_info)
   {
      added->info = *info;
      added->edited = *edited_info;
   }
   else
   {
      added->info.pNext = added->edited.pNext = nullptr;
      added->info.pQueueFamilyIndices = added->edited.pQueueFamilyIndices = nullptr;
      added->info.sharingMode = added->edited.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      if (added->refused.empty())
         added->refused = "it has an extension Luma can't repeat";
   }
   if (added->refused.empty() && (used.usage & COPIED) != COPIED)
      added->refused = "the device can't copy its contents";
   // Seen from the start
   if (state.observes.load(std::memory_order_acquire))
      added->layouts.assign(added->GetSubresourceCount(), VK_IMAGE_LAYOUT_UNDEFINED);
   std::unique_lock lock(state.mutex);
   state.images.insert_or_assign(ToId(image), added);
}

bool FinishCopies(const DeviceDispatch& dispatch)
{
   if (!dispatch.live_upgrades || dispatch.live_upgrades->pending.load(std::memory_order_acquire) == 0)
      return true;
   DeviceState& state = *dispatch.live_upgrades;
   std::vector<VkFence> fences;
   std::vector<Sync*> waited;
   {
      std::scoped_lock lock(state.submit_mutex);
      Collect(dispatch, state);
      for (const std::unique_ptr<Sync>& sync : state.syncs)
      {
         if (!sync->submitted)
            continue;
         fences.push_back(sync->fence);
         waited.push_back(sync.get());
         sync->waiters++;
      }
   }
   if (fences.empty())
      return true;
   const VkResult result = dispatch.functions.WaitForFences(dispatch.device, uint32_t(fences.size()), fences.data(), VK_TRUE, WAIT_NS);
   {
      std::scoped_lock lock(state.submit_mutex);
      for (Sync* const sync : waited)
         sync->waiters--;
   }
   if (result == VK_SUCCESS)
      return true;
   Log::Error("Upgrades: Luma's copy of an image hasn't ended after {} s, what the game destroys stays", WAIT_NS / 1'000'000'000);
   return false;
}

bool RemoveImage(const DeviceDispatch& dispatch, VkImage image)
{
   if (!dispatch.live_upgrades || replaying)
      return true;
   DeviceState& state = *dispatch.live_upgrades;
   std::shared_ptr<Image> removed;
   std::vector<std::shared_ptr<const Version>> versions;
   {
      std::unique_lock lock(state.mutex);
      const auto it = state.images.find(ToId(image));
      if (it == state.images.end())
         return true;
      removed = std::move(it->second);
      state.images.erase(it);
   }
   {
      // A switch may be under way, which has it still
      std::scoped_lock submit_lock(state.submit_mutex);
      std::erase_if(state.groups, [&](const std::vector<const Image*>& group) { return std::ranges::contains(group, removed.get()); });
      if (removed->IsBehind() && behind_images != 0)
         Mirrors::SetImagesBehind(--behind_images);
      std::unique_lock lock(state.mutex);
      for (std::shared_ptr<const Version>* version : {&removed->current, &removed->previous})
      {
         if (*version && !std::ranges::contains(versions, *version))
            versions.push_back(*version);
      }
   }
   if (!FinishCopies(dispatch))
      return false;
   // Its views keep the versions to know their own by
   for (const std::shared_ptr<const Version>& version : versions)
      DestroyVersion(dispatch, *version);
   return true;
}

bool AreCurrent(const DeviceDispatch& dispatch, std::span<const VkImageView> views)
{
   DeviceState* const state = dispatch.live_upgrades.get();
   if (!state)
      return true;
   std::scoped_lock submit_lock(state->submit_mutex);
   if (state->observes.load(std::memory_order_relaxed) || state->settings != GetSettings())
      return false;
   std::shared_lock lock(state->mutex);
   return std::ranges::all_of(views, [&](VkImageView view) {
      const auto it = state->views.find(ToId(view));
      if (it == state->views.end())
         return true;
      if (it->second->image->failed && it->second->image->IsBehind())
         return false;
      const std::shared_ptr<const Version>& current = it->second->image->current;
      return current ? it->second->Find(current) == view : it->second->game == view;
   });
}

bool AddImageView(const DeviceDispatch& dispatch, VkImageView view, const VkImageViewCreateInfo& game)
{
   if (!dispatch.live_upgrades || replaying)
      return true;
   DeviceState& state = *dispatch.live_upgrades;
   const std::shared_ptr<Image> image = FindImage(state, game.image);
   if (!image)
      return true;
   const auto added = std::make_shared<View>(view, image, game);
   std::unique_lock lock(state.mutex);
   for (auto* chain = static_cast<const VkBaseInStructure*>(game.pNext); chain; chain = chain->pNext)
   {
      if (chain->sType == VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO)
      {
         added->usage = *reinterpret_cast<const VkImageViewUsageCreateInfo*>(chain);
         added->usage->pNext = nullptr;
      }
      else
         image->refused = "it has a view with an extension Luma can't repeat";
   }
   added->info.pNext = nullptr;
   if (const auto it = state.views.find(ToId(view)); it != state.views.end() && it->second->game == view && it->second->image == image)
   {
      it->second->count++;
      return true;
   }
   state.views[ToId(view)] = added;
   if (AddViews(dispatch, state, added))
      return true;
   state.views.erase(ToId(view));
   for (const auto& [version, made] : added->versions)
   {
      state.views.erase(ToId(made));
      DestroyView(dispatch, made);
   }
   return false;
}

void RemoveImageView(const DeviceDispatch& dispatch, VkImageView view)
{
   if (!dispatch.live_upgrades || replaying)
      return;
   DeviceState& state = *dispatch.live_upgrades;
   std::shared_ptr<View> removed;
   {
      std::unique_lock lock(state.mutex);
      const auto it = state.views.find(ToId(view));
      if (it == state.views.end() || --it->second->count != 0)
         return;
      removed = std::move(it->second);
      state.views.erase(it);
      for (const auto& [version, made] : removed->versions)
      {
         // Another of the game's can have the same one, if the driver gives those that are alike one handle
         if (const auto known = state.views.find(ToId(made)); known != state.views.end() && known->second == removed)
            state.views.erase(known);
      }
   }
   for (const auto& [version, made] : removed->versions)
      DestroyView(dispatch, made);
}

void AddFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer, const VkFramebufferCreateInfo& game)
{
   // An imageless one gets its views with each pass
   if (!dispatch.live_upgrades || replaying || (game.flags & VK_FRAMEBUFFER_CREATE_IMAGELESS_BIT))
      return;
   auto added = std::make_shared<Framebuffer>(game, std::vector<VkImageView>(game.pAttachments, game.pAttachments + game.attachmentCount));
   added->info.pNext = nullptr;
   added->info.pAttachments = nullptr;
   DeviceState& state = *dispatch.live_upgrades;
   std::unique_lock lock(state.mutex);
   if (const auto it = state.framebuffers.find(ToId(framebuffer)); it != state.framebuffers.end() && it->second->attachments == added->attachments)
      it->second->count++;
   else if (std::ranges::any_of(added->attachments, [&](VkImageView view) { return state.views.contains(ToId(view)); }))
      state.framebuffers.insert_or_assign(ToId(framebuffer), std::move(added));
}

void RemoveFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer)
{
   if (!dispatch.live_upgrades || replaying)
      return;
   DeviceState& state = *dispatch.live_upgrades;
   std::shared_ptr<Framebuffer> removed;
   {
      std::unique_lock lock(state.mutex);
      const auto it = state.framebuffers.find(ToId(framebuffer));
      if (it == state.framebuffers.end() || --it->second->count != 0)
         return;
      removed = std::move(it->second);
      state.framebuffers.erase(it);
   }
   for (const auto& [attachments, made] : removed->versions)
      DestroyFramebuffer(dispatch, made);
}

void OnDescriptorInMemory(const DeviceDispatch& dispatch)
{
   if (dispatch.live_upgrades && !dispatch.live_upgrades->descriptors_in_memory.load(std::memory_order_relaxed))
      dispatch.live_upgrades->descriptors_in_memory = true;
}

// ---- Command buffers ----

void OnBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCommandBufferUsageFlags flags)
{
   Recording* const recording = FindLiveRecording(dispatch, command_buffer);
   if (!recording)
      return;
   const DeviceState& state = *dispatch.live_upgrades;
   recording->layouts.clear();
   recording->described.clear();
   recording->used.clear();
   recording->once = (flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0;
   recording->observed.store(state.observes.load(std::memory_order_acquire), std::memory_order_relaxed);
   recording->generation.store(state.generation.load(std::memory_order_acquire), std::memory_order_relaxed);
   recording->begun.store(state.presents.load(std::memory_order_relaxed), std::memory_order_release);
}

void OnReset(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
{
   if (Recording* const recording = FindLiveRecording(dispatch, command_buffer))
      recording->begun.store(0, std::memory_order_release);
}

void OnResetPool(const DeviceDispatch& dispatch, VkCommandPool pool)
{
   if (!dispatch.live_upgrades)
      return;
   std::shared_lock lock(dispatch.upgrades->recordings_mutex);
   const auto it = dispatch.upgrades->pools.find(ToId(pool));
   if (it == dispatch.upgrades->pools.end())
      return;
   for (const VkCommandBuffer command_buffer : it->second.command_buffers)
      dispatch.upgrades->recordings.at(command_buffer)->live.begun.store(0, std::memory_order_release);
}

std::span<const VkCommandBuffer> ExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries, std::vector<VkCommandBuffer>& kept)
{
   Recording* const primary = FindLiveRecording(dispatch, command_buffer);
   if (!primary)
      return secondaries;
   DeviceState& state = *dispatch.live_upgrades;
   std::vector<VkCommandBuffer> fitting;
   for (const VkCommandBuffer handle : secondaries)
   {
      Recording* const secondary = FindLiveRecording(dispatch, handle);
      if (!secondary)
      {
         fitting.push_back(handle);
         continue;
      }
      if (secondary->once)
         secondary->begun.store(0, std::memory_order_release);
      const uint64_t generation = primary->generation, other = secondary->generation;
      bool fits = true;
      if (generation != other)
      {
         std::shared_lock lock(state.mutex);
         fits = std::ranges::none_of(secondary->used, [&](const std::shared_ptr<Image>& image) { return image->GetVersion(generation) != image->GetVersion(other); });
      }
      if (!fits)
      {
         GetCounters().skipped_secondaries++;
         LogOnce(*dispatch.upgrades, "a secondary command buffer was recorded before its images changed, in a primary one recorded after: its draws are skipped until the game records it again");
         continue;
      }
      fitting.push_back(handle);
      // What it does isn't known, so what the primary one does isn't either
      if (!secondary->observed.load(std::memory_order_relaxed))
         primary->observed.store(false, std::memory_order_relaxed);
      if (!primary->observed.load(std::memory_order_relaxed))
         continue;
      primary->layouts.append_range(secondary->layouts);
      primary->described.append_range(secondary->described);
      for (const std::shared_ptr<Image>& image : secondary->used)
      {
         if (!std::ranges::contains(primary->used, image))
            primary->used.push_back(image);
      }
   }
   if (fitting.size() == secondaries.size())
      return secondaries;
   kept = std::move(fitting);
   return kept;
}

Call::Call(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer)
    : dispatch(dispatch), command_buffer(command_buffer)
{
   DeviceState* const following = (dispatch.objects ? GetFollowing(dispatch) : nullptr);
   if (!following)
      return;
   if (command_buffer == VK_NULL_HANDLE)
      generation = following->generation.load(std::memory_order_acquire);
   else
   {
      recording = FindLiveRecording(dispatch, command_buffer);
      if (!recording)
         return;
      generation = recording->generation.load(std::memory_order_relaxed);
      if (!recording->observed.load(std::memory_order_relaxed))
         recording = nullptr;
   }
   state = following;
}

void Call::Keep(const std::shared_ptr<Image>& image, VkImageLayout layout, const VkImageSubresourceRange& range)
{
   if (!recording)
      return;
   if (!std::ranges::contains(recording->used, image))
      recording->used.push_back(image);
   if (layout != VK_IMAGE_LAYOUT_UNDEFINED)
      recording->layouts.push_back({image, range, layout});
}

void Call::Describe(const std::shared_ptr<Image>& image, VkImageLayout layout, const VkImageSubresourceRange& range)
{
   if (!recording)
      return;
   const bool known = std::ranges::any_of(recording->described, [&](const Recording::Layout& other) {
      return other.image == image && other.layout == layout && std::memcmp(&other.range, &range, sizeof(range)) == 0;
   });
   if (!known)
      recording->described.push_back({image, range, layout});
}

VkImageView Call::UseDescribed(VkImageView view, VkImageLayout layout)
{
   if (const std::shared_ptr<View> found = FindLiveView(*state, view))
      Describe(found->image, layout, found->info.subresourceRange);
   return Use(view, VK_IMAGE_LAYOUT_UNDEFINED);
}

VkImage Call::Use(VkImage image, VkImageLayout layout, const VkImageSubresourceRange& range)
{
   const std::shared_ptr<Image> found = FindImage(*state, image);
   if (!found)
      return image;
   Keep(found, layout, range);
   std::shared_lock lock(state->mutex);
   return found->GetHandle(found->GetVersion(generation));
}

VkImage Call::Use(VkImage image, VkImageLayout layout, const VkImageSubresourceLayers& layers)
{
   return Use(image, layout, VkImageSubresourceRange{layers.aspectMask, layers.mipLevel, 1, layers.baseArrayLayer, layers.layerCount});
}

VkImageView Call::Use(VkImageView view, VkImageLayout layout, VkImageAspectFlags aspects)
{
   const std::shared_ptr<View> found = FindLiveView(*state, view);
   if (!found)
      return view;
   VkImageSubresourceRange range = found->info.subresourceRange;
   range.aspectMask = aspects;
   Keep(found->image, layout, range);
   std::shared_lock lock(state->mutex);
   const VkImageView version = found->Find(found->image->GetVersion(generation));
   return version != VK_NULL_HANDLE ? version : view;
}

void Call::KeepGroup(std::span<const VkImageView> views)
{
   if (!recording)
      return;
   std::vector<const Image*> group;
   for (const VkImageView view : views)
   {
      if (view == VK_NULL_HANDLE)
         continue;
      const std::shared_ptr<View> found = FindLiveView(*state, view);
      group.push_back(found ? found->image.get() : nullptr);
   }
   std::ranges::sort(group);
   group.erase(std::ranges::unique(group).begin(), group.end());
   if (group.size() < 2)
      return;
   std::scoped_lock lock(state->submit_mutex);
   state->groups.insert(std::move(group));
}

template <typename Barrier>
void Call::Change(Barrier& barrier, VkImageLayout layout)
{
   const bool moves = barrier.srcQueueFamilyIndex != barrier.dstQueueFamilyIndex;
   if (const std::shared_ptr<Image> image = moves ? FindImage(*state, barrier.image) : nullptr)
   {
      std::scoped_lock lock(state->submit_mutex);
      image->foreign = true;
   }
   barrier.image = Use(barrier.image, layout, barrier.subresourceRange);
}

void Call::Barriers(uint32_t count, const VkImageMemoryBarrier*& barriers)
{
   if (!state || count == 0)
      return;
   VkImageMemoryBarrier* const changed = arena.Copy(barriers, count);
   for (VkImageMemoryBarrier& barrier : std::span(changed, count))
      Change(barrier, barrier.newLayout);
   barriers = changed;
}

void Call::Dependencies(uint32_t count, const VkDependencyInfo*& infos, bool waits)
{
   if (!state || count == 0)
      return;
   VkDependencyInfo* const changed = arena.Copy(infos, count);
   for (VkDependencyInfo& info : std::span(changed, count))
   {
      VkImageMemoryBarrier2* const barriers = arena.Copy(info.pImageMemoryBarriers, info.imageMemoryBarrierCount);
      for (VkImageMemoryBarrier2& barrier : std::span(barriers, info.imageMemoryBarrierCount))
         Change(barrier, waits ? barrier.newLayout : VK_IMAGE_LAYOUT_UNDEFINED);
      info.pImageMemoryBarriers = barriers;
   }
   infos = changed;
}

void Call::Clear(VkImage& image, VkImageLayout layout, uint32_t count, const VkImageSubresourceRange* ranges)
{
   if (!state)
      return;
   const VkImage game = image;
   for (uint32_t i = 0; i < count; i++)
      image = Use(game, layout, ranges[i]);
}

VkDescriptorSet Call::GetSet(VkDescriptorSet game)
{
   const std::shared_ptr<Vk::DescriptorSet> set = dispatch.objects->sets.Find(game);
   if (!set || !set->layout)
      return game;
   const uint64_t last = state->generation.load(std::memory_order_acquire);
   std::shared_ptr<const SetCopy> copy;
   {
      std::scoped_lock lock(set->mutex);
      Vk::DescriptorSet::Switched& switched = set->switched[generation != last];
      const auto find = [&](const Vk::Descriptor& descriptor) { return FindLiveView(dispatch, *state, descriptor); };
      const auto choose = [&](const View& view, VkImageView now) {
         std::shared_lock lock(state->mutex);
         const VkImageView version = view.Find(view.image->GetVersion(generation));
         return version != VK_NULL_HANDLE ? version : now;
      };
      const bool known = switched.generation == generation;
      bool changed = false;
      const Vk::DescriptorSet::Bindings& bindings = set->GetBindings(*dispatch.objects);
      for (const auto& [slot, descriptors] : bindings)
      {
         if (known && !recording)
            break;
         for (const Vk::Descriptor& descriptor : descriptors)
         {
            const std::shared_ptr<View> view = find(descriptor);
            if (!view)
               continue;
            Keep(view->image, VK_IMAGE_LAYOUT_UNDEFINED, {});
            Describe(view->image, descriptor.layout, view->info.subresourceRange);
            changed |= choose(*view, descriptor.image->handle) != descriptor.image->handle;
         }
      }
      if (!known)
      {
         switched = {.generation = generation};
         if (changed && set->layout->copy == VK_NULL_HANDLE)
            LogOnce(*dispatch.upgrades, "a descriptor set that can't be copied got the view of an image that was made again, its draws read the one before");
         else if (changed)
         {
            const auto edit = [&](uint32_t, uint32_t, VkDescriptorType, const Vk::Descriptor& descriptor) -> Resources::Vulkan::SetWrite {
               const std::shared_ptr<View> view = find(descriptor);
               const VkImageView version = view ? choose(*view, descriptor.image->handle) : VkImageView(VK_NULL_HANDLE);
               if (!view || version == descriptor.image->handle)
                  return {};
               const Vk::Sampler* const sampler = descriptor.GetSampler();
               return {.image = VkDescriptorImageInfo{sampler ? sampler->handle : VkSampler(VK_NULL_HANDLE), version, descriptor.layout}};
            };
            if (std::shared_ptr<Vk::DescriptorSet::Substitute> made = Resources::Vulkan::CopySet(state->owner, dispatch, game, *set, edit))
            {
               const VkDescriptorSet handle = made->handle;
               // What it has now, for whatever follows the bind
               auto tracked = std::make_shared<Vk::DescriptorSet>();
               switched.copy = std::make_shared<SetCopy>(handle, std::move(made), dispatch.live_upgrades, tracked.get());
               tracked->layout = set->layout;
               Vk::DescriptorSet::Bindings switched_bindings = bindings;
               for (auto& [slot, descriptors] : switched_bindings)
               {
                  for (Vk::Descriptor& descriptor : descriptors)
                  {
                     if (const std::shared_ptr<View> view = find(descriptor))
                        descriptor.image = dispatch.objects->image_views.Find(choose(*view, descriptor.image->handle));
                  }
               }
               tracked->SetBindings(std::move(switched_bindings));
               {
                  std::scoped_lock sets_lock(state->sets_mutex);
                  state->copied_sets.insert(tracked.get());
               }
               Vk::AddOwnSet(*dispatch.objects, handle, std::move(tracked));
            }
         }
      }
      if (!switched.copy)
         return game;
      copy = std::static_pointer_cast<const SetCopy>(switched.copy);
   }
   if (Vk::CommandBuffer* const recorded = Vk::FindCommandBuffer(dispatch, command_buffer); recorded && !std::ranges::contains(recorded->kept, std::shared_ptr<const void>(copy)))
      recorded->kept.push_back(copy);
   return copy->handle;
}

void Call::Sets(uint32_t count, const VkDescriptorSet*& sets)
{
   if (!state || count == 0)
      return;
   VkDescriptorSet* const changed = arena.Copy(sets, count);
   for (VkDescriptorSet& set : std::span(changed, count))
      set = GetSet(set);
   sets = changed;
}

void Call::Sets(const VkBindDescriptorSetsInfoKHR*& info)
{
   if (!state)
      return;
   VkBindDescriptorSetsInfoKHR* const changed = arena.Copy(info, 1);
   Sets(changed->descriptorSetCount, changed->pDescriptorSets);
   info = changed;
}

void Call::Writes(uint32_t count, const VkWriteDescriptorSet*& writes)
{
   if (!state || count == 0)
      return;
   VkWriteDescriptorSet* const changed = arena.Copy(writes, count);
   for (VkWriteDescriptorSet& write : std::span(changed, count))
   {
      if (!HasImage(write.descriptorType) || write.descriptorCount == 0)
         continue;
      VkDescriptorImageInfo* const images = arena.Copy(write.pImageInfo, write.descriptorCount);
      for (VkDescriptorImageInfo& image : std::span(images, write.descriptorCount))
         image.imageView = UseDescribed(image.imageView, image.imageLayout);
      write.pImageInfo = images;
   }
   writes = changed;
}

void Call::Writes(const VkPushDescriptorSetInfoKHR*& info)
{
   if (!state)
      return;
   VkPushDescriptorSetInfoKHR* const changed = arena.Copy(info, 1);
   Writes(changed->descriptorWriteCount, changed->pDescriptorWrites);
   info = changed;
}

void Call::TemplateData(VkDescriptorUpdateTemplate update_template, const void*& data)
{
   const Vk::UpdateTemplate* const found = state ? dispatch.objects->update_templates.Get(update_template) : nullptr;
   if (!found || std::ranges::none_of(found->entries, [](const VkDescriptorUpdateTemplateEntry& entry) { return HasImage(entry.descriptorType) && entry.descriptorCount != 0; }))
      return;
   std::byte* const changed = arena.Copy(static_cast<const std::byte*>(data), Vk::GetTemplateSize(*found));
   for (const VkDescriptorUpdateTemplateEntry& entry : found->entries)
   {
      for (uint32_t i = 0; HasImage(entry.descriptorType) && i < entry.descriptorCount; i++)
      {
         auto& image = *reinterpret_cast<VkDescriptorImageInfo*>(changed + entry.offset + i * entry.stride);
         image.imageView = UseDescribed(image.imageView, image.imageLayout);
      }
   }
   data = changed;
}

void Call::TemplateData(const VkPushDescriptorSetWithTemplateInfoKHR*& info)
{
   if (!state)
      return;
   VkPushDescriptorSetWithTemplateInfoKHR* const changed = arena.Copy(info, 1);
   TemplateData(changed->descriptorUpdateTemplate, changed->pData);
   info = changed;
}

void Call::BeginPass(const VkRenderPassBeginInfo*& info)
{
   if (!state)
      return;
   VkRenderPassBeginInfo* const changed = arena.Copy(info, 1);
   std::vector<VkImageView> views;
   changed->framebuffer = GetFramebuffer(dispatch, *state, info->framebuffer, info->renderPass, generation, &views);
   const auto* const next = static_cast<const VkBaseInStructure*>(info->pNext);
   if (next && next->sType == VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO)
   {
      VkRenderPassAttachmentBeginInfo* const imageless = arena.Copy(reinterpret_cast<const VkRenderPassAttachmentBeginInfo*>(next), 1);
      views.assign(imageless->pAttachments, imageless->pAttachments + imageless->attachmentCount);
      VkImageView* const attachments = arena.Copy(imageless->pAttachments, imageless->attachmentCount);
      for (uint32_t i = 0; i < imageless->attachmentCount; i++)
         attachments[i] = Use(attachments[i], VK_IMAGE_LAYOUT_UNDEFINED);
      imageless->pAttachments = attachments;
      changed->pNext = imageless;
   }
   else if (Utils::Vulkan::FindInChain<VkRenderPassAttachmentBeginInfo>(info->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_ATTACHMENT_BEGIN_INFO))
      LogOnce(*dispatch.upgrades, "a pass's images are behind another extension of it, they're the ones before the settings changed");
   info = changed;
   if (!recording)
      return;
   KeepGroup(views);
   // Nothing of Luma's comes between its begin and its end: what it leaves is all there is to know
   const std::shared_ptr<const Vk::RenderPass> pass = dispatch.objects->render_passes.Find(info->renderPass);
   for (size_t i = 0; i < views.size(); i++)
   {
      const std::shared_ptr<View> view = FindLiveView(*state, views[i]);
      if (!view)
         continue;
      VkImageLayout layout = pass && i < pass->attachments.size() ? pass->attachments[i].finalLayout : UNKNOWN;
      // Its stencil's can be another one, which isn't kept
      if (pass && pass->extended && view->image->GetAspectCount() > 1 && layout != VK_IMAGE_LAYOUT_GENERAL && layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL &&
         layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL)
         layout = UNKNOWN;
      // A depth view's aspects don't matter to a pass
      VkImageSubresourceRange range = view->info.subresourceRange;
      range.aspectMask = view->image->aspects;
      Keep(view->image, layout, range);
   }
}

void Call::BeginRendering(const VkRenderingInfo*& info)
{
   if (!state)
      return;
   VkRenderingInfo* const changed = arena.Copy(info, 1);
   std::vector<VkImageView> views;
   const auto change = [&](const VkRenderingAttachmentInfo* attachments, uint32_t count, VkImageAspectFlags aspects) -> const VkRenderingAttachmentInfo* {
      VkRenderingAttachmentInfo* const copies = arena.Copy(attachments, count);
      for (uint32_t i = 0; copies && i < count; i++)
      {
         views.push_back(copies[i].imageView);
         copies[i].imageView = Use(copies[i].imageView, copies[i].imageLayout, aspects);
         if (copies[i].resolveMode == VK_RESOLVE_MODE_NONE || copies[i].imageView == VK_NULL_HANDLE)
            continue;
         views.push_back(copies[i].resolveImageView);
         copies[i].resolveImageView = Use(copies[i].resolveImageView, copies[i].resolveImageLayout, aspects);
      }
      return copies;
   };
   changed->pColorAttachments = change(info->pColorAttachments, info->colorAttachmentCount, VK_IMAGE_ASPECT_COLOR_BIT);
   changed->pDepthAttachment = change(info->pDepthAttachment, info->pDepthAttachment ? 1 : 0, VK_IMAGE_ASPECT_DEPTH_BIT);
   changed->pStencilAttachment = change(info->pStencilAttachment, info->pStencilAttachment ? 1 : 0, VK_IMAGE_ASPECT_STENCIL_BIT);
   KeepGroup(views);
   info = changed;
}

void Call::Begin(const VkCommandBufferBeginInfo*& info)
{
   const VkCommandBufferInheritanceInfo* const game = state && (info->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) ? info->pInheritanceInfo : nullptr;
   if (!game || game->framebuffer == VK_NULL_HANDLE)
      return;
   VkCommandBufferBeginInfo* const changed = arena.Copy(info, 1);
   VkCommandBufferInheritanceInfo* const inheritance = arena.Copy(game, 1);
   std::vector<VkImageView> views;
   inheritance->framebuffer = GetFramebuffer(dispatch, *state, game->framebuffer, game->renderPass, generation, &views);
   for (const VkImageView view : views)
      Use(view, VK_IMAGE_LAYOUT_UNDEFINED);
   changed->pInheritanceInfo = inheritance;
   info = changed;
}

// ---- Queues ----

Submit::Submit(const DeviceDispatch& dispatch, bool active, VkQueue queue)
    : dispatch(dispatch), queue(queue)
{
   if (DeviceState* const state = active ? GetFollowing(dispatch) : nullptr; state && state->observes.load(std::memory_order_acquire))
      submission = std::make_unique<Submission>(*state);
}

Submit::~Submit() = default;

std::pair<bool, VkCommandBuffer> Submit::Add(VkCommandBuffer command_buffer)
{
   Recording* const recording = FindLiveRecording(dispatch, command_buffer);
   if (!recording)
      return {true, VK_NULL_HANDLE};
   if (!submission)
   {
      if (recording->once)
         recording->begun.store(0, std::memory_order_release);
      return {true, VK_NULL_HANDLE};
   }
   DeviceState& state = submission->state;
   // Together with what it tells, for a present on another thread
   std::scoped_lock submit_lock(state.submit_mutex);
   if (recording->once)
   {
      if (const uint64_t begun = recording->begun.exchange(0, std::memory_order_acq_rel))
         submission->begun.emplace_back(recording, begun);
   }
   if (!recording->observed.load(std::memory_order_relaxed))
   {
      // What it does to the layouts isn't known
      for (const std::shared_ptr<Image>& image : GetImages(state))
      {
         submission->Keep(image);
         image->layouts.clear();
         image->described.clear();
      }
      return {true, VK_NULL_HANDLE};
   }
   if (state.queue == VK_NULL_HANDLE && !recording->used.empty() && !Hooks::Vulkan::LacksGraphics(dispatch, queue))
      state.queue = queue;
   std::vector<Move> moves;
   for (const std::shared_ptr<Image>& image : recording->used)
      submission->Keep(image);
   {
      std::shared_lock lock(state.mutex);
      for (const std::shared_ptr<Image>& image : recording->used)
      {
         image->foreign |= queue != state.queue;
         const bool needs_current = recording->generation.load(std::memory_order_relaxed) >= image->since;
         if (image->current == image->previous || needs_current == image->in_current)
            continue;
         if (queue != state.queue)
         {
            LogOnce(*dispatch.upgrades, "another queue runs a command buffer from before a change of its images, with what they were then");
            continue;
         }
         moves.push_back(needs_current ? MakeMove(*image, image->previous, image->current) : MakeMove(*image, image->current, image->previous));
      }
   }
   VkCommandBuffer before = VK_NULL_HANDLE;
   if (!moves.empty())
   {
      Sync* const sync = BeginSync(dispatch, state);
      if (!sync)
      {
         LogOnce(*dispatch.upgrades, "there is no memory to copy the contents of an image that was made again, a command buffer with it isn't run");
         return {false, VK_NULL_HANDLE};
      }
      Hooks::Scope::Guard scope;
      RecordMoves(dispatch, sync->command_buffer, moves);
      submission->syncs.push_back(sync);
      if (dispatch.functions.EndCommandBuffer(sync->command_buffer) != VK_SUCCESS)
         return {false, VK_NULL_HANDLE};
      before = sync->command_buffer;
      for (const Move& move : moves)
         move.image->in_current = !move.image->in_current;
   }
   for (const std::vector<Recording::Layout>* const layouts : {&recording->layouts, &recording->described})
   {
      for (const Recording::Layout& layout : *layouts)
         submission->Keep(layout.image);
   }
   for (const Recording::Layout& layout : recording->layouts)
      Apply(layout, false);
   for (const Recording::Layout& layout : recording->described)
      Apply(layout, true);
   return {true, before};
}

void Submit::Finish(bool submitted)
{
   if (!submission || (submitted && submission->syncs.empty()))
      return;
   DeviceState& state = submission->state;
   std::scoped_lock lock(state.submit_mutex);
   if (submitted)
   {
      for (Sync* const sync : submission->syncs)
         OnSubmitted(dispatch, queue, *sync);
      return;
   }
   // Nothing of it ran, and the game can submit it again
   for (Sync* const sync : submission->syncs)
   {
      sync->used = false;
      state.pending--;
   }
   for (const auto& [recording, begun] : submission->begun)
      recording->begun.store(begun, std::memory_order_release);
   std::shared_lock images_lock(state.mutex);
   for (Submission::Before& before : submission->before)
   {
      Image& image = *before.image;
      if (image.current != before.current || image.previous != before.previous)
         continue;
      image.in_current = before.in_current;
      image.layouts = std::move(before.layouts);
      image.described = std::move(before.described);
   }
}

void OnPresent(const DeviceDispatch& dispatch, VkQueue queue)
{
   if (!dispatch.live_upgrades)
      return;
   DeviceState& state = *dispatch.live_upgrades;
   const uint64_t now = ++state.presents;
   std::scoped_lock lock(state.submit_mutex);
   DestroySets(dispatch, state);
   DestroyRetired(dispatch, state, now);
   const bool goes_back = !state.goes_back && state.descriptors_in_memory.load(std::memory_order_relaxed) && HasVersions(state);
   if (const Settings settings = GetSettings(); settings != state.settings || goes_back)
   {
      state.settings = settings;
      state.goes_back |= goes_back;
      Request(dispatch, state, queue, now);
   }
   if (!state.observes.load(std::memory_order_relaxed))
      return;
   const Recordings recordings = FindRecordings(dispatch, state, now);
   // On the queue that has the images only
   const bool can_retire = state.queue == VK_NULL_HANDLE || state.queue == queue;
   if (!recordings.old && can_retire)
      Retire(dispatch, state, queue, now);
   if (state.switching)
   {
      const uint64_t waited = now - state.requested;
      std::string_view reason;
      if (recordings.blind)
         reason = PRERECORDED;
      else if (recordings.old)
         reason = "the game still has command buffers from before the last change";
      else if (state.queue == VK_NULL_HANDLE)
         reason = NOT_USED;
      else if (state.queue != queue)
         reason = OTHER_QUEUE;
      else if (recordings.kept_secondary)
         reason = PRERECORDED_SECONDARY;
      // They're recorded ahead of the frame they're for: some are lost then
      else if (recordings.secondary && waited < RERECORDED_WITHIN)
         reason = "the game is recording secondary command buffers";
      else if (waited < FIRST_PRESENTS)
         reason = "the settings have just changed";
      const std::vector<std::shared_ptr<Image>> images = GetImages(state);
      if (reason.empty())
      {
         if (std::vector<std::shared_ptr<Image>> ready = FindReady(dispatch, state); !ready.empty())
            Switch(dispatch, state, queue, std::move(ready));
      }
      uint32_t behind = 0;
      bool waits = false;
      for (const std::shared_ptr<Image>& image : images)
      {
         if (!image->IsBehind())
            continue;
         behind++;
         if (!reason.empty())
            image->reason = reason;
         waits |= !reason.empty() || image->reason.empty() || image->reason == NOT_USED;
      }
      if (behind_images.exchange(behind) != behind)
         Mirrors::SetImagesBehind(behind);
      if (!waits || waited > WAIT_PRESENTS)
         Finish(state);
   }
   if (!state.switching && can_retire && !FindRecordings(dispatch, state, now).old)
   {
      Retire(dispatch, state, queue, now);
      Watch(state, false);
   }
}
} // namespace Live
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
