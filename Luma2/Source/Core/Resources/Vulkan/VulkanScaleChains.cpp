#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <format>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Log/Log.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/Vulkan/VulkanKnownImages.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "System/JobQueue.hpp"
#include "System/Paths.hpp"

// Scaling::Mode::ResourcesAndViewports. Direct3D gives a target of the window's draws a mirror of another size right away. A Vulkan image has
// its size from its creation, so its draws teach Luma how the game makes it, as with the upgrades by chain: the ones made like it are scaled.
// The rules that pick them are Direct3D's. The images of one pass must have one size, so all of them are scaled or none is.
namespace Luma {
namespace Resources {
namespace Upgrade {
namespace Vulkan {
namespace {
enum class ScaleState : uint32_t
{
   Unknown,
   Scaled,
   Kept, // Something needs it in the game's size
};

struct ScaledKind
{
   Made made;
   // When it was learned
   VkExtent2D render = {};
   VkExtent2D output = {};
   ScaleState state = ScaleState::Unknown;
   Chains::OriginKind origin = Chains::OriginKind::Rule;
   uint32_t shader_hash = 0;
};

// Bump when ScaledKind's layout changes, or Made's
constexpr uint32_t KINDS_VERSION = 1;
constexpr size_t MAX_KINDS = 256;

// Of the process: a device made again goes on with them. Never held with another lock.
std::mutex kinds_mutex;
std::vector<ScaledKind> kinds;
bool kinds_loaded = false;
uint64_t kinds_rules = 0; // GetRulesGeneration then
uint32_t kinds_sizes = 0; // GetSizeRulesHash then
std::atomic<uint32_t> generation = 1; // Of `kinds`, for Image::scale_state
std::mutex file_mutex; // The jobs that save, `kinds_mutex` can be taken inside

std::filesystem::path GetPath()
{
   return System::Paths::GetCache() / L"Vulkan" / L"ScaledImages.bin";
}

// Of the rules that can change while the game runs
uint32_t GetSizeRulesHash()
{
   const Rules& rules = GetRules();
   std::vector<uint32_t> values = {rules.aspect_ratio_pixel_threshold};
   for (const auto& [filter, format, size] : rules.custom_dimensions)
      values.insert(values.end(), {filter.x, filter.y, filter.z, filter.w, uint32_t(format), size.x, size.y, size.z, size.w});
   return HashValues(values);
}

uint32_t GetScaleRulesHash()
{
   const Scaling::Options& options = Scaling::GetOptions();
   std::vector<uint32_t> values = {GetSizeRulesHash(), uint32_t(options.mode), uint32_t(Chains::GetOptions().mode)};
   for (const std::vector<uint32_t>* window : {&options.activate_after_hashes, &options.deactivate_at_hashes})
   {
      values.push_back(uint32_t(window->size()));
      values.append_range(*window);
   }
   std::vector<uint32_t> seeds;
   for (const auto& [hash, seed] : Chains::GetOptions().seeds)
   {
      if (seed.scale)
         seeds.push_back(hash);
   }
   std::ranges::sort(seeds);
   values.append_range(seeds);
   return HashValues(values, GetRulesHash());
}

void Save()
{
   std::scoped_lock file_lock(file_mutex);
   std::vector<ScaledKind> saved;
   {
      std::scoped_lock lock(kinds_mutex);
      saved = kinds;
   }
   WriteKnownImages(GetPath(), {KINDS_VERSION, GetScaleRulesHash()}, saved);
}

void OnChange()
{
   generation.fetch_add(1, std::memory_order_release);
   System::Jobs::Queue("Saving scaled images", Save, [] { return System::Jobs::Outcome(); }, System::Jobs::Priority::Low);
}

Math::uint2 ToSize(VkExtent2D extent)
{
   return {extent.width, extent.height};
}

// `size` is to `now` what `known` was to `then`, however the game rounds
bool HasRatio(VkExtent2D known, VkExtent2D then, VkExtent2D size, Math::uint2 now)
{
   if (then.width == 0 || then.height == 0 || now.x == 0 || now.y == 0)
      return false;
   const auto is_near = [](uint32_t known_size, uint32_t known_render, uint32_t made, uint32_t render) {
      const double ratio = double(render) / known_render;
      return std::abs(double(made) - known_size * ratio) <= std::max(1.0, ratio);
   };
   return is_near(known.width, then.width, size.width, now.x) && is_near(known.height, then.height, size.height, now.y);
}

// With `kinds_mutex` held. What kept its size for the last rules may not have to with these.
void FollowRules()
{
   const uint64_t rules = GetRulesGeneration();
   if (std::exchange(kinds_rules, rules) == rules)
      return;
   const uint32_t sizes = GetSizeRulesHash();
   if (std::exchange(kinds_sizes, sizes) == sizes || std::erase_if(kinds, [](const ScaledKind& kind) { return kind.state == ScaleState::Kept; }) == 0)
      return;
   generation.fetch_add(1, std::memory_order_release);
}

// With `kinds_mutex` held. The exact size first: another resolution's can be near it.
ScaledKind* FindKind(const Made& made, Math::uint2 render)
{
   FollowRules();
   auto it = std::ranges::find_if(kinds, [&](const ScaledKind& kind) { return AreAlike(kind.made, made) && kind.made.size.width == made.size.width && kind.made.size.height == made.size.height; });
   if (it == kinds.end())
      it = std::ranges::find_if(kinds, [&](const ScaledKind& kind) { return AreAlike(kind.made, made) && (AreSameSize(kind.made, made) || HasRatio(kind.made.size, kind.render, made.size, render)); });
   return it != kinds.end() ? &*it : nullptr;
}

TextureInfo DescribeGame(const Image& image)
{
   TextureInfo info = Describe(image, image.format.game);
   info.width = image.game_extent.width;
   info.height = image.game_extent.height;
   return info;
}

// The game renders below the output's resolution, as far as it's told, and its images can be made for that. Nothing can be said about them otherwise.
bool IsUpscaling(const FrameState& frame)
{
   return Scaling::IsEnabled() && Mirrors::AreUpgradesOn() && frame.render.x < frame.output.x;
}

bool HasShape(const TextureInfo& info, const FrameState& frame)
{
   return info.gpu_only && info.depth_or_layers == 1 && !info.cube &&
      Scaling::ShouldScaleTexture(info, frame, {.active = true, .from_output_sized_source = true, .aspect_ratio_pixel_threshold = GetRules().aspect_ratio_pixel_threshold});
}

// Of one that isn't decided on yet
bool CanScale(const Image& image, const FrameState& frame)
{
   return !image.IsResized() && HasShape(DescribeGame(image), frame);
}

void SetWaiting(const Image& image, bool waits)
{
   if (image.waits.exchange(waits) == waits)
      return;
   if (waits)
      GetCounters().waiting_images++;
   else
      GetCounters().waiting_images--;
}

ScaleState GetScaleState(const DeviceDispatch& dispatch, const DeviceState& state, const Image& image)
{
   if (image.swapchain)
      return ScaleState::Kept;
   const uint32_t current = generation.load(std::memory_order_acquire) << 2;
   const uint32_t cached = image.scale_state.load(std::memory_order_relaxed);
   if ((cached & ~3u) == current)
      return ScaleState(cached & 3u);
   const Made made = DescribeMade(state, image);
   const Math::uint2 render = GetFrameState(dispatch.device).render;
   ScaleState found = ScaleState::Unknown;
   {
      std::scoped_lock lock(kinds_mutex);
      if (const ScaledKind* kind = FindKind(made, render))
         found = kind->state;
   }
   if (found == ScaleState::Kept)
      SetWaiting(image, false);
   image.scale_state.store(current | uint32_t(found), std::memory_order_relaxed);
   return found;
}

void Keep(const Made& made)
{
   {
      std::scoped_lock lock(kinds_mutex);
      ScaledKind* known = FindKind(made, {});
      if (known && known->state == ScaleState::Kept)
         return;
      if (known)
         known->state = ScaleState::Kept;
      else if (kinds.size() < MAX_KINDS)
         kinds.push_back({.made = made, .state = ScaleState::Kept});
      else
         return;
   }
   OnChange();
}

// Between the images of a chain, as the Direct3D ones decide it
bool LearnFrom(const DeviceDispatch& dispatch, DeviceState& state, const Image& source, const Image& target, const Chains::Origin& origin)
{
   const bool source_scaled = GetScaleState(dispatch, state, source) == ScaleState::Scaled;
   if (!source_scaled && !source.upgraded)
      return false;
   const FrameState frame = GetFrameState(dispatch.device);
   if (!source_scaled && (source.extent.width != frame.output.x || source.extent.height != frame.output.y))
      return false;
   const TextureInfo from = Describe(source, source.format.real), to = DescribeGame(target);
   return (Scaling::CanScaleSameFormat(from, to) || Chains::CanPropagate(from, to, GetRules().aspect_ratio_pixel_threshold)) && LearnScale(dispatch, state, target, origin);
}
} // namespace

void PrepareScaling(DeviceState& state)
{
   state.scales = Scaling::GetOptions().mode == Scaling::Mode::ResourcesAndViewports;
   if (!Scaling::Vulkan::ResizesImages())
      return;
   std::scoped_lock lock(kinds_mutex);
   if (std::exchange(kinds_loaded, true))
      return;
   FollowRules(); // Those of the file are for these
   KnownImages<ScaledKind> known = ReadKnownImages<ScaledKind>(GetPath(), KINDS_VERSION, MAX_KINDS);
   if (known.header.rules != GetScaleRulesHash())
      return;
   kinds = std::move(known.entries);
   generation.fetch_add(1, std::memory_order_release);
   Log::Info("Scaling: {} kinds of images are known to be scaled or to keep their size", kinds.size());
}

std::optional<ScaledSize> FindScaledSize(const DeviceDispatch& dispatch, const VkImageCreateInfo& info)
{
   const DeviceState& state = *dispatch.upgrades;
   const Made made = DescribeMade(state, info);
   const FrameState now = GetFrameState(dispatch.device);
   // The game renders at the output's resolution now. Until it scaled something for this output, that only says nobody told its render resolution yet.
   if (now.render.x >= now.output.x && now.output.x != 0 && state.scaled_output.load(std::memory_order_relaxed) == now.output)
      return std::nullopt;
   std::optional<ScaledKind> found;
   {
      std::scoped_lock lock(kinds_mutex);
      if (const ScaledKind* kind = FindKind(made, now.render); kind && kind->state == ScaleState::Scaled)
         found = *kind;
   }
   if (!found || info.tiling != VK_IMAGE_TILING_OPTIMAL)
      return std::nullopt;
   const ScaledKind& kind = *found;
   // The resolutions aren't known yet when the game makes them ahead of its first frame, and the render one may follow later
   FrameState then = {.output = made.swapchain_size.width != 0 ? ToSize(made.swapchain_size) : ToSize(kind.output)};
   if (HasRatio(kind.made.size, kind.render, made.size, now.render) && now.render.x < then.output.x)
      then.render = now.render;
   else if (made.size.width == kind.made.size.width && made.size.height == kind.made.size.height)
      then.render = ToSize(kind.render);
   else
      then.render = {uint32_t(std::lround(double(kind.render.width) * then.output.x / kind.output.width)), uint32_t(std::lround(double(kind.render.height) * then.output.y / kind.output.height))};
   const TextureInfo game = {.dimension = info.imageType == VK_IMAGE_TYPE_2D ? Dimension::Texture2D : Dimension::Texture3D, .width = info.extent.width, .height = info.extent.height, .depth_or_layers = info.arrayLayers, .gpu_only = true};
   if (!HasShape(game, then))
      return std::nullopt;
   return ScaledSize{Scaling::ComputeScaledSize({game.width, game.height}, then.render, then.output), {kind.origin, kind.shader_hash}};
}

bool KeepsSize(const DeviceState& state, const VkImageCreateInfo& info)
{
   const Made made = DescribeMade(state, info);
   std::scoped_lock lock(kinds_mutex);
   const ScaledKind* kind = FindKind(made, {});
   return kind && kind->state == ScaleState::Kept;
}

void KeepSize(const DeviceState& state, const VkImageCreateInfo& info)
{
   Keep(DescribeMade(state, info));
}

void KeepSize(DeviceState& state, const Image& image, std::string_view reason)
{
   LogOnce(state, std::format("the {}x{} images like one of VkFormat {} keep their size from their next creation on, {}", image.game_extent.width, image.game_extent.height, uint32_t(image.format.game), reason));
   SetWaiting(image, false);
   Keep(DescribeMade(state, image));
}

bool IsScaling(const DeviceDispatch& dispatch, const DeviceState& state)
{
   return state.scales && Scaling::IsEnabled() && Mirrors::AreUpgradesOn() && Scaling::IsActiveOnCurrentThread(dispatch.device);
}

bool IsToBeScaled(const DeviceDispatch& dispatch, const DeviceState& state, const Image& image)
{
   return state.scales && GetScaleState(dispatch, state, image) == ScaleState::Scaled;
}

bool MayScale(const DeviceDispatch& dispatch, const DeviceState& state, const Image& image)
{
   // A scaled one too: it may still have its old size
   const ScaleState known = GetScaleState(dispatch, state, image);
   if (known == ScaleState::Scaled)
      return !image.waits.load(std::memory_order_relaxed);
   return known == ScaleState::Unknown && CanScale(image, GetFrameState(dispatch.device));
}

bool LearnScale(const DeviceDispatch& dispatch, DeviceState& state, const Image& image, const Chains::Origin& origin)
{
   const ScaleState known = GetScaleState(dispatch, state, image);
   if (known == ScaleState::Scaled && !image.scaled)
      SetWaiting(image, true);
   const FrameState frame = GetFrameState(dispatch.device);
   if (frame.render.x < frame.output.x)
      state.scaled_output.store(frame.output, std::memory_order_relaxed);
   // The output is another one now
   if (known == ScaleState::Scaled && image.scaled && image.game_extent.width == frame.render.x && image.game_extent.height == frame.render.y)
      SetWaiting(image, image.extent.width != frame.output.x || image.extent.height != frame.output.y);
   if (known != ScaleState::Unknown || !CanScale(image, frame))
      return false;
   const Made made = DescribeMade(state, image);
   {
      std::scoped_lock lock(kinds_mutex);
      if (const ScaledKind* kind = FindKind(made, frame.render))
      {
         // Known by the resolution the game renders at now, the last answer was for another one
         image.scale_state.store(generation.load(std::memory_order_relaxed) << 2 | uint32_t(kind->state), std::memory_order_relaxed);
         SetWaiting(image, kind->state == ScaleState::Scaled);
         return false;
      }
      if (kinds.size() >= MAX_KINDS)
         return false;
      kinds.push_back({.made = made, .render = {frame.render.x, frame.render.y}, .output = {frame.output.x, frame.output.y}, .state = ScaleState::Scaled, .origin = origin.kind, .shader_hash = origin.shader_hash});
   }
   SetWaiting(image, true);
   const Math::uint2 size = Scaling::ComputeScaledSize({image.game_extent.width, image.game_extent.height}, frame.render, frame.output);
   Log::Info("Scaling: a {}x{} image of VkFormat {} ({} 0x{:08X}) and those made like it get {}x{} when the game makes them again, at the latest with its next start",
      image.game_extent.width, image.game_extent.height, uint32_t(image.format.game), Chains::GetOriginName(origin.kind), origin.shader_hash, size.x, size.y);
   OnChange();
   return true;
}

void LearnScaleFromCopy(const DeviceDispatch& dispatch, DeviceState& state, VkImage source, VkImage target)
{
   if (!IsScaling(dispatch, state))
      return;
   const std::shared_ptr<const Image> from = FindImage(state, source), to = FindImage(state, target);
   if (from && to && from != to && MayScale(dispatch, state, *to))
      LearnFrom(dispatch, state, *from, *to, {Chains::OriginKind::DirectChain});
}

bool LearnScaleFromCall(const DeviceDispatch& dispatch, DeviceState& state, uint32_t shader_hash, const Image& source, const Image& target)
{
   return LearnFrom(dispatch, state, source, target, {Chains::OriginKind::IndirectChain, shader_hash});
}

void AgreeOnScale(const DeviceDispatch& dispatch, DeviceState& state, const Views& views, bool fixed)
{
   if (!state.scales)
      return;
   const FrameState frame = GetFrameState(dispatch.device);
   if (!IsUpscaling(frame))
      return;
   const auto get_state = [&](const std::shared_ptr<const ImageView>& view) { return view ? GetScaleState(dispatch, state, *view->image) : ScaleState::Kept; };
   const auto is_scaled = [&](const std::shared_ptr<const ImageView>& view) { return get_state(view) == ScaleState::Scaled; };
   if (std::ranges::none_of(views, is_scaled) || (!fixed && std::ranges::all_of(views, is_scaled)))
      return;
   const auto can_follow = [&](const std::shared_ptr<const ImageView>& view) {
      const ScaleState known = get_state(view);
      return known == ScaleState::Scaled || (known == ScaleState::Unknown && CanScale(*view->image, frame));
   };
   const bool follows = !fixed && IsScaling(dispatch, state) && std::ranges::all_of(views, can_follow);
   // The answers of the first change with what's learned
   std::vector<const Image*> changed;
   for (const auto& view : views)
   {
      if (view && is_scaled(view) != follows)
         changed.push_back(view->image.get());
   }
   for (const Image* image : changed)
   {
      if (follows)
         LearnScale(dispatch, state, *image, {Chains::OriginKind::IndirectChain});
      else
         KeepSize(state, *image, "a pass draws to it together with one that can't be scaled, or outside of the scaling window");
   }
}

void KeepClashing(const DeviceDispatch& dispatch, DeviceState& state, const Views& views)
{
   for (const auto& view : views)
   {
      if (!view || !view->image->IsResized() || (view->image->scaled ? !IsUpscaling(GetFrameState(dispatch.device)) : !Scaling::IsEnabled() || !Mirrors::AreUpgradesOn()))
         continue;
      if (GetScaleState(dispatch, state, *view->image) != ScaleState::Kept)
         KeepSize(state, *view->image, "a pass draws to it and to one that isn't resized alike. Until the game makes it again it's drawn in the smaller of the two sizes");
   }
}
} // namespace Vulkan
} // namespace Upgrade

std::optional<Mirrors::Vulkan::SeededTarget> Mirrors::Vulkan::SeedScaledTarget(VkCommandBuffer command_buffer, uint32_t slot, uint32_t shader_hash)
{
   using namespace Upgrade::Vulkan;
   const std::shared_ptr<DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(command_buffer);
   const Tracking::Vulkan::CommandBuffer* recorded = dispatch && dispatch->objects && dispatch->upgrades ? Tracking::Vulkan::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
   if (!recorded || slot >= recorded->state.targets.colors.size() || !IsScaling(*dispatch, *dispatch->upgrades))
      return std::nullopt;
   const std::shared_ptr<const Image> image = FindImage(*dispatch->upgrades, recorded->state.targets.colors[slot].view.get());
   if (!image)
      return std::nullopt;
   LearnScale(*dispatch, *dispatch->upgrades, *image, {Chains::OriginKind::Seed, shader_hash});
   return SeededTarget{{image->extent.width, image->extent.height}, image->scaled};
}
} // namespace Resources
} // namespace Luma
