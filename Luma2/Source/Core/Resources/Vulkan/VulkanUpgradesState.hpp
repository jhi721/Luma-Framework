#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Common/Math.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"
#include "Hooks/Vulkan/VulkanTable.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Utils/Vulkan/VulkanArena.hpp"

// What the VulkanUpgrades*.cpp share
namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
using Hooks::Vulkan::Table;
using Hooks::Vulkan::ToId;

inline constexpr Math::float2 UNSCALED = {1.f, 1.f};

// An upgraded one, or one of DeviceState::plain_images
struct Image
{
   VkImage handle = VK_NULL_HANDLE;
   VkImageType type = VK_IMAGE_TYPE_2D;
   VkExtent3D extent = {};
   VkExtent3D game_extent = {}; // Another one when it's resized (Rules::custom_dimensions)
   uint32_t layers = 1;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   FormatPair format;
   VkImageCreateFlags flags = 0;
   VkImageUsageFlags usage = 0;
   VkImageUsageFlags game_usage = 0;
   VkImageCreateFlags game_flags = 0;
   VkImageTiling tiling = VK_IMAGE_TILING_OPTIMAL;
   uint32_t mips = 1;
   int64_t saved_bytes = 0;
   bool upgraded = false; // In another format or another size
   bool scaled = false; // Resized by the scaling window's draws, not by the rules
   bool linear = false; // A resized one can be filtered while it's scaled
   Chains::Origin origin; // Why
   bool swapchain = false;
   mutable std::atomic<uint32_t> scale_state = 0; // GetScaleState's last answer
   mutable std::atomic<bool> waits = false; // The game has to make it again for its new size
   mutable std::atomic<bool> learned = false; // One of the images the chains know: nothing is to be found out about it any more

   ~Image();

   bool HasOtherFormat() const { return format.game != format.real; }

   bool IsResized() const { return extent.width != game_extent.width || extent.height != game_extent.height; }

   Math::uint2 GetSize(uint32_t level) const { return {GetMipSize(extent.width, level), GetMipSize(extent.height, level)}; }

   Math::uint2 GetGameSize(uint32_t level) const { return {GetMipSize(game_extent.width, level), GetMipSize(game_extent.height, level)}; }

   // Of the game's coordinates in it
   Math::float2 GetScale(uint32_t level) const
   {
      const Math::uint2 size = GetSize(level), game = GetGameSize(level);
      return {float(size.x) / float(game.x), float(size.y) / float(game.y)};
   }
};

// How the game made an image, as it asked
struct Made
{
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkImageUsageFlags usage = 0;
   VkImageCreateFlags flags = 0;
   VkImageType type = VK_IMAGE_TYPE_2D;
   uint32_t mips = 1;
   uint32_t layers = 1;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   VkExtent2D size = {};
   VkExtent2D swapchain_size = {}; // Then: an image that follows it has another size when it changes
};

struct ImageView
{
   std::shared_ptr<const Image> image;
   VkFormat game_format = VK_FORMAT_UNDEFINED;
   VkImageSubresourceRange range = {};
};

// The game's, and the same pass for the real formats of its framebuffers
struct RenderPass
{
   // One the twin can't do, between two formats. Of attachments.
   struct Resolve
   {
      uint32_t source = 0;
      uint32_t target = 0;
      VkImageLayout source_layout = VK_IMAGE_LAYOUT_UNDEFINED; // After the pass
      VkImageLayout target_layout = VK_IMAGE_LAYOUT_UNDEFINED;
      bool keeps_target = false; // What's around the pass's area
      uint32_t view_mask = 0;
   };

   struct Twin
   {
      std::vector<VkFormat> formats; // Per attachment, UNDEFINED for one that isn't upgraded
      VkRenderPass handle = VK_NULL_HANDLE;
      const TargetFormats* target = nullptr;
      std::vector<Resolve> resolves; // To do after it
   };

   const std::string* game_pass = nullptr;
   // The create info, whole and Luma's own: of one of the two versions. The formats are changed in it while a twin is made.
   std::mutex mutex;
   Utils::Vulkan::Arena arena;
   bool extended = false;
   VkRenderPassCreateInfo info = {};
   VkRenderPassCreateInfo2 info2 = {};
   std::vector<std::unique_ptr<const Twin>> twins;
   // The attachments in the order `game_pass` tells them, then those it leaves out: the place of one is the same in all the passes of one
   // `game_pass`, its index in a pass may not be
   std::vector<uint32_t> references;
};

struct Framebuffer
{
   std::vector<VkFormat> formats; // As Twin's, empty when nothing is upgraded
   std::vector<std::shared_ptr<const ImageView>> views; // Then, null for those Luma has nothing to know about
   std::vector<VkImageView> handles; // Theirs, only when `clashes`
   bool clashes = false; // Its images aren't resized alike
   uint32_t layers = 1;
   Math::float2 scale = UNSCALED; // Of the game's coordinates in it
   Math::uint2 size = {}; // Its own
   // An imageless one, which gets its views when a pass begins
   bool imageless = false;
   VkFramebufferCreateInfo info = {};
   std::vector<VkFramebufferAttachmentImageInfo> images;
   Utils::Vulkan::Arena arena;

   struct Twin
   {
      std::vector<VkFormat> formats;
      std::vector<VkImageUsageFlags> usages; // 0 for the game's
      std::vector<Math::uint2> sizes; // Its images', 0 for the game's
      Math::uint2 size = {};
      VkFramebuffer handle = VK_NULL_HANDLE;
   };

   std::mutex mutex;
   std::vector<Twin> twins;
};

// A pipeline whose pixel shader is one of Chains' seeds
struct SeedPipeline
{
   uint32_t shader_hash = 0;
   std::vector<uint8_t> slots;
   uint32_t subpass = 0;
   const std::string* game_pass = nullptr; // Null with dynamic rendering
};

// A draw or a dispatch whose descriptors tell what else is to be upgraded
struct LearningCall
{
   const Shaders::Database::Shader* shader = nullptr;
   Tracking::Vulkan::BoundDescriptors descriptors;
   std::vector<std::shared_ptr<const Image>> targets; // A draw's, for the chains
   bool scales = false; // In the scaling window
   std::vector<std::shared_ptr<const Image>> scale_targets; // A draw's, for the scaling
   std::shared_ptr<Learned> learned; // What came of it, never null
};

// An image of the game's format a copy goes through
struct Temporary
{
   VkImage image = VK_NULL_HANDLE;
   VkDeviceMemory memory = VK_NULL_HANDLE;
   VkFormat format = VK_FORMAT_UNDEFINED;
   VkImageType type = VK_IMAGE_TYPE_2D;
   VkExtent3D extent = {};
   uint32_t layers = 1;
   uint64_t bytes = 0;
};

// A resolve between two formats, to do when the pass being recorded ended
struct PendingResolve
{
   std::shared_ptr<const ImageView> source;
   std::shared_ptr<const ImageView> target;
   VkImageLayout source_layout = VK_IMAGE_LAYOUT_UNDEFINED;
   VkImageLayout target_layout = VK_IMAGE_LAYOUT_UNDEFINED;
   bool keeps_target = true;
   VkRect2D area = {};
   uint32_t layers = 1;
   uint32_t view_mask = 0;
};

// Of a command buffer, since it began
struct Recorded
{
   const TargetFormats* formats = nullptr; // Of the pass it's in
   VkPipeline pipeline = VK_NULL_HANDLE; // The game's graphics one
   const TargetFormats* pipeline_formats = nullptr; // What it was bound for
   bool inherits = false; // A secondary one that continues a pass
   std::string inherited; // Dynamic rendering: the game's formats
   Math::float2 scale = UNSCALED; // Of the game's coordinates in the pass it's in
   std::optional<VkRect2D> area; // Of a scaled pass, none for a secondary one
   std::vector<PendingResolve> resolves;
   bool refused = false; // The driver refused what a pass in it needs: it must not run until it begins again
   bool skipped = false; // A secondary one that couldn't run as it is. With `formats_mutex`.
   // The render pass it's in, as `game_pass` and `formats` of RenderPass and its Twin
   const std::string* pass = nullptr;
   std::vector<VkFormat> attachments; // By RenderPass::references

   // Only with seeds: the pass it's in, null with dynamic rendering, and its attachments' views (the color ones with dynamic rendering)
   bool in_pass = false;
   std::shared_ptr<RenderPass> render_pass;
   std::vector<std::shared_ptr<const ImageView>> targets;
   bool used_in_pass = false; // `pipeline`: the pass it was bound for has begun
   bool rebinds = false; // Luma is about to bind `pipeline` again

   // Only with DeviceState::follows_calls: what the last draw and the last dispatch looked at ran with. The same again tells nothing new.
   struct Call
   {
      std::shared_ptr<const Tracking::Vulkan::Pipeline> pipeline; // Kept: shader objects make one with each bind, and the next could get its address
      uint32_t set_order = 0;
      uint32_t pass_order = 0;
      bool scales = false;

      bool operator==(const Call&) const = default;
   };

   std::array<Call, 2> calls;
   std::optional<uint32_t> candidates_pass; // The pass_order `candidates` is of
   std::vector<std::shared_ptr<const Image>> candidates; // The pass's targets a draw could tell something about
   std::vector<LearningCall> calls_in_memory; // Their descriptors are read at the submit
   std::shared_ptr<Learned> learned; // Since the last TakeLearned, null for nothing
};

struct Recording : Recorded
{
   uint32_t queue_family = UINT32_MAX;
   std::vector<Temporary> temporaries; // Free once it begins again
   Live::Recording live;

   // A secondary one, kept when it begins again: the last pass it was to run in, which is most likely the next one too. With `formats_mutex`.
   struct Ran
   {
      const std::string* pass = nullptr;
      std::vector<VkFormat> attachments; // By RenderPass::references
      std::string inherited;
      const TargetFormats* formats = nullptr;
      Math::float2 scale = UNSCALED;
   } ran;
};

struct CommandPool
{
   uint32_t queue_family = UINT32_MAX;
   std::vector<VkCommandBuffer> command_buffers;
};

struct DeviceState
{
   VkDevice device = VK_NULL_HANDLE;
   Hooks::Vulkan::DeviceFunctions functions;
   VkPhysicalDeviceMemoryProperties memory = {};
   std::vector<VkQueueFlags> queue_families;
   bool storage_without_format = false; // The device can read and write storage images declared without a format
   std::vector<uint32_t> storage_formats; // SpvImageFormat of those to patch out of the shaders

   bool upgrades = false; // The rules want some. A Development device has this state without any.
   std::atomic<bool> active = false; // An image was upgraded, ever: nothing is looked up before. From the start with `learned_usages`.
   bool scales = false; // Mode::ResourcesAndViewports: the draws of the scaling window tell which images to scale
   std::atomic<bool> has_resized = false; // An image was made in another size, ever: no coordinates change before
   std::atomic<Math::uint2> scaled_output; // The output's size when something was scaled last
   bool has_seeds = false; // Chains' seeds name render targets
   bool follows_calls = false; // They name storage images, or draws and dispatches pass upgrades on
   VkImageUsageFlags learned_usages = 0; // Of the images that can turn out to be such an output or a chain's: one of these is needed
   Table<SeedPipeline> seed_pipelines;
   Table<Image> images;
   Table<ImageView> views;
   // In the game's format, but made with more usages than it asked for, or what a pass may resolve an upgraded one to or from
   std::atomic<bool> has_plain_images = false;
   Table<Image> plain_images;
   Table<ImageView> plain_views;
   Table<RenderPass> passes;
   Table<Framebuffer> framebuffers;
   // The game's last swapchain: multisampled targets that resolve to it are upgraded with it
   std::atomic<VkFormat> swapchain_format = VK_FORMAT_UNDEFINED;
   std::atomic<VkExtent2D> swapchain_size;

   // `formats_mutex` can be taken inside a RenderPass's or `recordings_mutex`, `temporaries_mutex` inside `recordings_mutex`. Nothing else nests.
   std::mutex formats_mutex;
   std::set<std::string> game_passes;
   std::map<std::string, std::unique_ptr<TargetFormats>> formats;
   std::map<VkFormat, std::pair<VkFormat, uint32_t>> view_formats; // Game's to real, and how many views
   // What secondary command buffers that don't name their images are recorded for: the last formats of their pass, or the ones they were
   // wrong about. And the scale of the game's coordinates in it.
   std::map<const std::string*, std::pair<std::vector<VkFormat>, Math::float2>> last_formats; // By RenderPass::references
   std::map<std::string, std::pair<const TargetFormats*, Math::float2>> last_rendering;

   std::atomic<bool> has_refused = false; // A recording was, ever: nothing is looked up at a submit before
   std::shared_mutex recordings_mutex;
   std::unordered_map<VkCommandBuffer, std::unique_ptr<Recording>> recordings;
   std::unordered_map<uint64_t, CommandPool> pools;

   std::mutex temporaries_mutex;
   std::vector<Temporary> free_temporaries;

   // By GetKind: what the game was last told of the memory of an image it hasn't made yet (vkGetDeviceImageMemoryRequirements)
   std::mutex told_mutex;
   std::map<std::vector<uint32_t>, VkMemoryRequirements> told_requirements;

   std::mutex logged_mutex;
   std::set<std::string> logged;
};

struct Counters
{
   std::atomic<uint32_t> images = 0;
   std::atomic<uint32_t> refused_images = 0;
   std::atomic<uint32_t> passes = 0;
   std::atomic<uint32_t> converted_copies = 0;
   std::atomic<uint32_t> unhandled_copies = 0;
   std::atomic<uint32_t> skipped_secondaries = 0;
   std::atomic<uint32_t> stale_secondaries = 0;
   std::atomic<uint32_t> patched_shaders = 0;
   std::atomic<uint32_t> waiting_images = 0;
};

Counters& GetCounters();
// A warning, once for each text on the device
void LogOnce(DeviceState& state, std::string text);
// Null when nothing was upgraded yet
DeviceState* GetActive(const DeviceDispatch& dispatch);
// Null when nothing was, and no image has other usages than the game's either
DeviceState* GetTracking(const DeviceDispatch& dispatch);

inline bool HasImage(VkDescriptorType type)
{
   return type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER || type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || type == VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
}

// Upgraded or plain, null for the others
std::shared_ptr<const ImageView> FindView(const DeviceState& state, VkImageView view);
Recording* FindRecording(DeviceState& state, VkCommandBuffer command_buffer);
Made DescribeMade(const DeviceState& state, const Image& image);
Made DescribeMade(const DeviceState& state, const VkImageCreateInfo& info);
VkFormatFeatureFlags GetFeatures(const DeviceDispatch& dispatch, VkFormat format);
bool IsImageSupported(const DeviceDispatch& dispatch, const VkImageCreateInfo& info);
// Any but the size
bool AreAlike(const Made& a, const Made& b);
// `made` has its size, or the one it has now that the swapchain is as large as `made`'s
bool AreSameSize(const Made& known, const Made& made);
// Of what starts the chains
uint32_t GetRulesHash();
void DestroyTemporary(const DeviceState& state, const Temporary& temporary);
// Its temporaries can be used again
void ReleaseTemporaries(DeviceState& state, Recording& recording);
// ---- Upgrades by shader output and by chain. Nothing of it does anything without either. ----

// With the device's creation
void PrepareSeeds(DeviceState& state);
// Those of the images known
std::vector<VkFormat> GetLearnedFormats();
// The kinds of images known
uint32_t GetLearnedCount();
// Upgraded or plain, null for the others
std::shared_ptr<const Image> FindImage(const DeviceState& state, VkImage image);
// Of a tracked view, which may be null
std::shared_ptr<const Image> FindImage(const DeviceState& state, const Tracking::Vulkan::ImageView* view);
// The image, unless it's in another format already
std::shared_ptr<const Image> FindInGameFormat(const DeviceState& state, VkImage image);
// Why, when the game makes an image like one of them
std::optional<Chains::Origin> FindLearned(const DeviceState& state, const VkImageCreateInfo& info);
// What is done with one of these may tell that it's to be upgraded
bool MayLearn(const DeviceState& state, VkFormat format, VkImageUsageFlags game_usage);
// The game copies one to another, which the rules leave alone
void LearnFromCopy(DeviceState& state, const Image& source, VkImage target);
void EnterPass(DeviceState& state, Recording& recording, std::shared_ptr<RenderPass> render_pass, std::vector<std::shared_ptr<const ImageView>> targets);
void LeavePass(Recording& recording);
// The recording's pipeline was bound
void OnBindSeed(DeviceState& state, Recording& recording);

// As the rules see it, in the game's format or the real one, and in its real size
TextureInfo Describe(const Image& image, VkFormat format);

// ---- The images to scale (Scaling::Mode::ResourcesAndViewports) and the ones that have to keep their size (VulkanScaleChains.cpp) ----

using Views = std::vector<std::shared_ptr<const ImageView>>;

// With the device's creation, when images can be resized
void PrepareScaling(DeviceState& state);

// The new size of an image the game makes like one the window's draws write
struct ScaledSize
{
   Math::uint2 size = {};
   Chains::Origin origin;
};

std::optional<ScaledSize> FindScaledSize(const DeviceDispatch& dispatch, const VkImageCreateInfo& info);
// One like it has to keep it
bool KeepsSize(const DeviceState& state, const VkImageCreateInfo& info);
// Those made like it aren't resized any more
void KeepSize(const DeviceState& state, const VkImageCreateInfo& info);
void KeepSize(DeviceState& state, const Image& image, std::string_view reason);
// The window is open on this thread
bool IsScaling(const DeviceDispatch& dispatch, const DeviceState& state);
// A seed draws or writes to it in the window
// Whether that was news
bool LearnScale(const DeviceDispatch& dispatch, DeviceState& state, const Image& image, const Chains::Origin& origin);
void LearnScaleFromCopy(const DeviceDispatch& dispatch, DeviceState& state, VkImage source, VkImage target);
// Those made like it are, it may still have the game's size itself
bool IsToBeScaled(const DeviceDispatch& dispatch, const DeviceState& state, const Image& image);
// Of a draw's targets or a dispatch's storage images those that aren't decided on yet
bool MayScale(const DeviceDispatch& dispatch, const DeviceState& state, const Image& image);
// A draw or a dispatch of the window reads `source` for `target`
bool LearnScaleFromCall(const DeviceDispatch& dispatch, DeviceState& state, uint32_t shader_hash, const Image& source, const Image& target);
// A pass draws to all of `views`, null for the ones Luma doesn't know: all are scaled or none is. `fixed`: it has another one.
void AgreeOnScale(const DeviceDispatch& dispatch, DeviceState& state, const Views& views, bool fixed);
// Their sizes don't fit together: those made like the resized ones aren't resized any more
void KeepClashing(const DeviceDispatch& dispatch, DeviceState& state, const Views& views);

// With the device's teardown
void DestroyPasses(DeviceState& state);
} // namespace Vulkan
} // namespace Upgrade
} // namespace Resources
} // namespace Luma
