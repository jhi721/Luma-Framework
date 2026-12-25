#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Resources/Vulkan/VulkanOwner.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

// Upgrades switched while the game runs: turned on or off, or with other rules. A format and a size are an image's for good, so the ones that
// change are made again, as if the game had: Luma repeats the game's own creations of the image, its views and its framebuffers, with the rules of
// now. The game goes on with its handles, and its calls get those of the new image. A command buffer uses the images of when it began: the
// contents are copied over between two command buffers that use different ones, in the layouts the game's barriers and passes tell. Until all of
// them are known an image keeps what it has, and so does one that can't follow (GetInfos says why).
namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
namespace Live {
using Hooks::Vulkan::DeviceDispatch;

struct DeviceState;
struct Image;
struct Submission;

// Of a command buffer
struct Recording
{
   // The rest of an image's layout from here on, as a command of it told
   struct Layout
   {
      std::shared_ptr<Image> image;
      VkImageSubresourceRange range = {};
      VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
   };

   std::atomic<uint64_t> generation = 0; // The images it uses
   std::atomic<uint64_t> begun = 0; // The present it began after. 0 once the game can't submit it any more without beginning it again.
   std::atomic<bool> observed = false; // `layouts` and `used` are kept
   bool once = false; // VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT
   bool secondary = false;
   std::vector<Layout> layouts;
   std::vector<Layout> described; // What the descriptors it binds say, each once
   std::vector<std::shared_ptr<Image>> used;
};

struct Stats
{
   uint32_t switched = 0; // Images Luma made again
   uint64_t bytes = 0; // Theirs. The game's own keep their memory.
   uint32_t behind = 0; // Those that should have another format or size than they do
   uint32_t switches = 0; // Times some followed
   uint32_t copies = 0; // Of the contents of one image
};

struct Info
{
   std::string game; // The handle the game has
   std::string current; // The one its calls get
   VkFormat game_format = VK_FORMAT_UNDEFINED;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkExtent2D game_size = {};
   VkExtent2D size = {};
   std::string reason; // Why it's behind, empty when it isn't
};

// Before the game gets the device, after the upgrades' state
void OnCreateDevice(VkDevice device);
// While the device lives, before the upgrades' state goes
void OnDestroyDevice(const DeviceDispatch& dispatch);
// Of what Luma makes for them. Null without upgrades.
std::shared_ptr<Resources::Vulkan::Owner> GetOwner(const DeviceDispatch& dispatch);
Stats GetStats();
// The switched ones and the ones behind
std::vector<Info> GetInfos();

// ---- The game's objects ----

// This thread makes one of the game's objects again for Live
bool IsRepeating();
// The create info with the usages the copy of its contents needs, if the device supports it
VkImageCreateInfo GetCopyableInfo(const DeviceDispatch& dispatch, const VkImageCreateInfo& info);
// `game` is the game's create info, `edited` the one its module made of it and `used` the image's
void AddImage(const DeviceDispatch& dispatch, VkImage image, const VkImageCreateInfo& game, const VkImageCreateInfo& edited, const VkImageCreateInfo& used);
// Before it's destroyed: waits for Luma's copies of its contents. False if they don't end: it can't be destroyed.
bool RemoveImage(const DeviceDispatch& dispatch, VkImage image);
// Before the memory is freed, as RemoveImage
bool FinishCopies(const DeviceDispatch& dispatch);
// False with one of an image that has another in its place now or failed to get it, and for all while images change
bool AreCurrent(const DeviceDispatch& dispatch, std::span<const VkImageView> views);
// False when the driver has no memory for the other image's
bool AddImageView(const DeviceDispatch& dispatch, VkImageView view, const VkImageViewCreateInfo& game);
void RemoveImageView(const DeviceDispatch& dispatch, VkImageView view);
void AddFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer, const VkFramebufferCreateInfo& game);
void RemoveFramebuffer(const DeviceDispatch& dispatch, VkFramebuffer framebuffer);
// The game puts descriptors in memory itself: what they name can't change
void OnDescriptorInMemory(const DeviceDispatch& dispatch);

// ---- Command buffers ----

void OnBegin(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, VkCommandBufferUsageFlags flags);
void OnReset(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer);
void OnResetPool(const DeviceDispatch& dispatch, VkCommandPool pool);
// Without the secondary ones that use other images than the primary one, in `kept` then
std::span<const VkCommandBuffer> ExecuteCommands(const DeviceDispatch& dispatch, VkCommandBuffer command_buffer, std::span<const VkCommandBuffer> secondaries, std::vector<VkCommandBuffer>& kept);

// The arguments of one of the game's calls, changed in place to the images it's to use. What they point to then is this object's.
class Call
{
public:
   // `command_buffer` null: one that isn't of a command buffer
   Call(const DeviceDispatch* dispatch, bool active, VkCommandBuffer command_buffer);

   void Barriers(uint32_t count, const VkImageMemoryBarrier*& barriers);
   // `waits`: the ones that do what they say, not vkCmdSetEvent2's
   void Dependencies(uint32_t count, const VkDependencyInfo*& infos, bool waits = true);
   void Clear(VkImage& image, VkImageLayout layout, uint32_t count, const VkImageSubresourceRange* ranges);

   template <typename Region>
   void Copy(VkImage& source, VkImageLayout source_layout, VkImage& target, VkImageLayout target_layout, uint32_t count, const Region* regions)
   {
      if (!state)
         return;
      const VkImage game_source = source, game_target = target;
      for (uint32_t i = 0; i < count; i++)
      {
         source = Use(game_source, source_layout, regions[i].srcSubresource);
         target = Use(game_target, target_layout, regions[i].dstSubresource);
      }
   }

   void Copy(VkImage& image, VkImageLayout layout, uint32_t count, const auto* regions)
   {
      if (!state)
         return;
      const VkImage game = image;
      for (uint32_t i = 0; i < count; i++)
         image = Use(game, layout, regions[i].imageSubresource);
   }

   // One of the VkCopyImageInfo2 kind
   template <typename CopyInfo>
   void Copy(const CopyInfo*& info)
   {
      if (!state)
         return;
      CopyInfo* const copy = arena.Copy(info, 1);
      if constexpr (requires { copy->srcImage; copy->dstImage; })
         Copy(copy->srcImage, copy->srcImageLayout, copy->dstImage, copy->dstImageLayout, copy->regionCount, copy->pRegions);
      else if constexpr (requires { copy->srcImage; })
         Copy(copy->srcImage, copy->srcImageLayout, copy->regionCount, copy->pRegions);
      else
         Copy(copy->dstImage, copy->dstImageLayout, copy->regionCount, copy->pRegions);
      info = copy;
   }

   void Sets(uint32_t count, const VkDescriptorSet*& sets);
   void Sets(const VkBindDescriptorSetsInfoKHR*& info);
   void Writes(uint32_t count, const VkWriteDescriptorSet*& writes);
   void Writes(const VkPushDescriptorSetInfoKHR*& info);
   void TemplateData(VkDescriptorUpdateTemplate update_template, const void*& data);
   void TemplateData(const VkPushDescriptorSetWithTemplateInfoKHR*& info);
   void BeginPass(const VkRenderPassBeginInfo*& info);
   void BeginRendering(const VkRenderingInfo*& info);
   // What a secondary command buffer inherits
   void Begin(const VkCommandBufferBeginInfo*& info);

private:
   VkImage Use(VkImage image, VkImageLayout layout, const VkImageSubresourceLayers& layers);
   VkImage Use(VkImage image, VkImageLayout layout, const VkImageSubresourceRange& range);
   // `aspects`: those an attachment has in the layout
   VkImageView Use(VkImageView view, VkImageLayout layout, VkImageAspectFlags aspects = 0);
   // `layout`: the one it's in from then on
   template <typename Barrier>
   void Change(Barrier& barrier, VkImageLayout layout);
   void Keep(const std::shared_ptr<Image>& image, VkImageLayout layout, const VkImageSubresourceRange& range);
   void Describe(const std::shared_ptr<Image>& image, VkImageLayout layout, const VkImageSubresourceRange& range);
   // For one of a descriptor
   VkImageView UseDescribed(VkImageView view, VkImageLayout layout);
   void KeepGroup(std::span<const VkImageView> views);
   VkDescriptorSet GetSet(VkDescriptorSet set);

   const DeviceDispatch* dispatch = nullptr;
   DeviceState* state = nullptr; // Null: every call stays as it is
   VkCommandBuffer command_buffer = VK_NULL_HANDLE;
   Recording* recording = nullptr;
   uint64_t generation = 0;
   Utils::Vulkan::Arena arena;
};

// ---- Queues ----

// Around one of the game's submits
class Submit
{
public:
   Submit(const DeviceDispatch& dispatch, bool active, VkQueue queue);
   ~Submit();
   Submit(const Submit&) = delete;
   Submit& operator=(const Submit&) = delete;

   // The command buffers may need others between them
   bool IsFollowing() const { return submission != nullptr; }

   // In their order. Luma's to run right before it, null for none. False if it can't run: it isn't submitted then.
   std::pair<bool, VkCommandBuffer> Add(VkCommandBuffer command_buffer);
   // After the driver's
   void Finish(bool submitted);

private:
   const DeviceDispatch& dispatch;
   VkQueue queue = VK_NULL_HANDLE;
   std::unique_ptr<Submission> submission;
};

// In the game's present on `queue`, once the settings of the frame are applied
void OnPresent(const DeviceDispatch& dispatch, VkQueue queue);
} // namespace Live
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
