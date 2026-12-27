#include "Resources/Vulkan/VulkanSamplers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <ranges>
#include <utility>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/Vulkan/VulkanLiveUpgrades.hpp"
#include "Resources/Vulkan/VulkanOwner.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanSetCopies.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"

namespace Luma {
namespace Resources {
namespace Samplers {
namespace Vulkan {
namespace {
namespace Vk = Tracking::Vulkan;
using Mirror = std::shared_ptr<const Vk::Sampler>;
} // namespace

struct DeviceState
{
   std::shared_ptr<Resources::Vulkan::Owner> owner;
   VkPhysicalDeviceLimits limits = {};
   uint32_t budget = 0; // Of the device's samplers, which the game needs too
   std::atomic<uint32_t> samplers = 0;
   std::atomic<uint32_t> sets = 0;
   std::atomic<bool> reported_budget = false;
   std::atomic<bool> reported_update_after_bind = false;
};

namespace {
// What GetMirrorDesc reads and changes
struct SamplerDesc
{
   uint32_t Filter = 0;
   uint32_t MaxAnisotropy = 0;
   float MipLODBias = 0.f;
   float MinLOD = 0.f;
};

std::optional<VkSamplerCreateInfo> GetMirrorInfo(const DeviceState& state, const VkSamplerCreateInfo& info, float offset)
{
   constexpr uint32_t FILTER_MIN_MAG_MIP_LINEAR = 0x15;
   constexpr uint32_t FILTER_ANISOTROPIC = 0x55;
   constexpr uint32_t FILTER_COMPARISON = 0x80;
   if (!state.owner->creation.sampler_anisotropy || info.magFilter != VK_FILTER_LINEAR || info.minFilter != VK_FILTER_LINEAR ||
      (!info.anisotropyEnable && info.mipmapMode != VK_SAMPLER_MIPMAP_MODE_LINEAR) || info.unnormalizedCoordinates)
      return std::nullopt;
   if (GetOptions().bias_only)
   {
      if (offset == 0.f || !info.anisotropyEnable || info.compareEnable || info.mipLodBias != 0.f)
         return std::nullopt;
      VkSamplerCreateInfo biased = info;
      biased.mipLodBias = std::clamp(offset, -state.limits.maxSamplerLodBias, state.limits.maxSamplerLodBias);
      return biased;
   }
   const SamplerDesc desc = {(info.anisotropyEnable ? FILTER_ANISOTROPIC : FILTER_MIN_MAG_MIP_LINEAR) | (info.compareEnable ? FILTER_COMPARISON : 0u),
      info.anisotropyEnable ? uint32_t(info.maxAnisotropy) : 1u, info.mipLodBias, info.minLod};
   const std::optional<SamplerDesc> mirror_desc = GetMirrorDesc(desc, offset);
   if (!mirror_desc)
      return std::nullopt;
   VkSamplerCreateInfo mirror = info;
   mirror.anisotropyEnable = VK_TRUE;
   mirror.maxAnisotropy = std::min(float(mirror_desc->MaxAnisotropy), state.limits.maxSamplerAnisotropy);
   mirror.mipLodBias = std::clamp(mirror_desc->MipLODBias, -state.limits.maxSamplerLodBias, state.limits.maxSamplerLodBias);
   mirror.minLod = mirror_desc->MinLOD;
   if (info.anisotropyEnable && mirror.maxAnisotropy == info.maxAnisotropy && mirror.mipLodBias == info.mipLodBias && mirror.minLod == info.minLod)
      return std::nullopt;
   return mirror;
}

Mirror CreateMirror(const std::shared_ptr<DeviceState>& state, const VkSamplerCreateInfo& info)
{
   VkSampler handle = VK_NULL_HANDLE;
   Hooks::Scope::Guard scope;
   if (const VkResult result = state->owner->functions.CreateSampler(state->owner->device, &info, nullptr, &handle); result != VK_SUCCESS)
   {
      Log::Warning("Vulkan: vkCreateSampler failed ({}) for a sampler upgrade: the game's own is used", int32_t(result));
      return nullptr;
   }
   state->samplers++;
   std::shared_ptr<Vk::Sampler> mirror = Vk::MakeSampler(info);
   mirror->handle = handle;
   mirror->owned = std::make_shared<Resources::Vulkan::Owned>(state->owner, [handle, counted = std::weak_ptr(state)](const Resources::Vulkan::Owner& owner) {
      owner.functions.DestroySampler(owner.device, handle, nullptr);
      if (const std::shared_ptr<DeviceState> device = counted.lock())
         device->samplers--;
   });
   return mirror;
}

VkSampler GetHandle(const Mirror& mirror, VkSampler game)
{
   return mirror ? mirror->handle : game;
}

// The game's set with the samplers of `selection`. The set is locked.
std::shared_ptr<const Vk::DescriptorSet::Substitute> CreateSubstitute(const std::shared_ptr<DeviceState>& state, const DeviceDispatch& dispatch, VkDescriptorSet game,
   Vk::DescriptorSet& set, const Selection& selection)
{
   std::vector<Mirror> mirrors;
   const auto edit = [&](uint32_t slot, uint32_t, VkDescriptorType type, const Vk::Descriptor& descriptor) -> Resources::Vulkan::SetWrite {
      if (!Vk::HasSampler(type) || !descriptor.sampler || !set.layout->bindings.at(slot).immutable_samplers.empty())
         return {};
      const Mirror mirror = selection.Choose(descriptor.sampler.get());
      // As with a view, but a mirror outlives the game's
      if (!mirror && dispatch.objects->samplers.Find(descriptor.sampler->handle) != descriptor.sampler)
         return {.skip = true};
      if (mirror)
         mirrors.push_back(mirror);
      return {.image = VkDescriptorImageInfo{GetHandle(mirror, descriptor.sampler->handle), descriptor.image ? descriptor.image->handle : VkImageView(VK_NULL_HANDLE), descriptor.layout}};
   };
   const std::shared_ptr<Vk::DescriptorSet::Substitute> substitute = Resources::Vulkan::CopySet(state->owner, dispatch, game, set, edit, [counted = std::weak_ptr(state)] {
      if (const std::shared_ptr<DeviceState> device = counted.lock())
         device->sets--;
   });
   if (!substitute)
      return nullptr;
   state->sets++;
   substitute->mirrors = std::move(mirrors);
   return substitute;
}

// The set to bind in place of the game's `set`, null for the game's own
std::shared_ptr<const Vk::DescriptorSet::Substitute> FindSubstitute(const DeviceDispatch& dispatch, VkDescriptorSet game, Vk::DescriptorSet* set, const Selection& selection)
{
   const std::shared_ptr<DeviceState>& state = dispatch.samplers;
   std::scoped_lock lock(set->mutex);
   if (set->checked && set->checked->first == selection.swapping && (!selection.swapping || set->checked->second == selection.offset))
      return set->substitute;
   set->checked.emplace(selection.swapping, selection.offset);
   set->substitute = nullptr;
   if (set->HasSamplersOf(selection))
      return nullptr;
   const bool changed = std::ranges::any_of(set->GetBindings(*dispatch.objects), [&](const auto& entry) {
      const auto binding = set->layout->bindings.find(entry.first);
      return binding != set->layout->bindings.end() && Vk::HasSampler(binding->second.type) && binding->second.immutable_samplers.empty() &&
         std::ranges::any_of(entry.second, [&](const Vk::Descriptor& descriptor) { return selection.Choose(descriptor.sampler.get()) != descriptor.mirror; });
   });
   if (!changed)
   {
      set->KnowSamplers(selection);
      return nullptr;
   }
   if (set->layout->copy == VK_NULL_HANDLE)
   {
      if (!state->reported_update_after_bind.exchange(true))
         Log::Info("Vulkan: the game has descriptor sets that can't be copied: their upgraded samplers only change when the game writes them");
      return nullptr;
   }
   set->substitute = CreateSubstitute(state, dispatch, game, *set, selection);
   return set->substitute;
}
} // namespace

void OnCreateDevice(VkDevice device)
{
   const std::shared_ptr<DeviceDispatch> dispatch = IsNeeded() ? Hooks::Vulkan::FindDevice(device) : nullptr;
   if (!dispatch || !dispatch->objects)
      return;
   if (!dispatch->creation.sampler_anisotropy)
   {
      Log::Warning("Vulkan: the device has no anisotropic filtering, the game's samplers aren't upgraded");
      return;
   }
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch->physical_device);
   if (!instance || !instance->get_physical_device_properties)
      return;
   VkPhysicalDeviceProperties properties = {};
   instance->get_physical_device_properties(dispatch->physical_device, &properties);
   constexpr uint32_t MAX_SAMPLERS = 1024;
   auto state = std::make_shared<DeviceState>();
   state->owner = std::make_shared<Resources::Vulkan::Owner>(*dispatch);
   state->limits = properties.limits;
   state->budget = std::min(properties.limits.maxSamplerAllocationCount / 4, MAX_SAMPLERS);
   dispatch->samplers = std::move(state);
}

void OnDestroyDevice(const DeviceDispatch& dispatch)
{
   if (dispatch.samplers)
      dispatch.samplers->owner->ReleaseAll();
}

Mirror Selection::Choose(const Vk::Sampler* sampler) const
{
   if (!swapping || !sampler || !sampler->info || !dispatch)
      return nullptr;
   const std::shared_ptr<DeviceState>& state = dispatch->samplers;
   std::scoped_lock lock(sampler->mutex);
   const auto same = std::ranges::find(sampler->mirrors, offset, &std::pair<float, Mirror>::first);
   if (same != sampler->mirrors.end())
      return same->second;
   const std::optional<VkSamplerCreateInfo> info = GetMirrorInfo(*state, *sampler->info, offset);
   Mirror mirror;
   if (info && state->samplers.load(std::memory_order_relaxed) < state->budget)
      mirror = CreateMirror(state, *info);
   else if (info)
   {
      if (!state->reported_budget.exchange(true))
         Log::Warning("Vulkan: {} sampler upgrades exist already, the ones with the nearest LOD bias are used from now on", state->budget);
      is_exact = false;
      const auto nearest = std::ranges::min_element(sampler->mirrors, {}, [&](const std::pair<float, Mirror>& made) { return std::abs(made.first - offset); });
      return nearest != sampler->mirrors.end() ? nearest->second : nullptr;
   }
   sampler->mirrors.emplace_back(offset, mirror);
   return mirror;
}

VkSampler Selection::Choose(VkSampler game) const
{
   // Only handles are kept: another thread may be destroying a sampler that the device ignores
   struct Cached
   {
      uint64_t table = 0;
      uint64_t version = 0;
      VkSampler game = VK_NULL_HANDLE;
      VkSampler chosen = VK_NULL_HANDLE;
      float offset = 0.f;
   };

   if (!swapping)
      return game;
   thread_local std::array<Cached, 16> cache;
   const auto& samplers = dispatch->objects->samplers;
   const uint64_t version = samplers.GetVersion(game);
   Cached& cached = cache[samplers.Mix(Hooks::Vulkan::ToId(game)) % cache.size()];
   if (cached.table == samplers.GetId() && cached.version == version && cached.game == game && cached.offset == offset)
      return cached.chosen;
   const bool was_exact = std::exchange(is_exact, true);
   const VkSampler chosen = GetHandle(Choose(samplers.Find(game).get()), game);
   if (is_exact)
      cached = {samplers.GetId(), version, game, chosen, offset};
   is_exact = is_exact && was_exact;
   return chosen;
}

Selection GetSelection(const DeviceDispatch& dispatch)
{
   if (!dispatch.samplers)
      return {};
   // In steps nobody sees: a resolution that changes each frame would use up the samplers, and copy every set again
   constexpr float STEPS = 16.f;
   const bool swapping = IsSwapping();
   return {&dispatch, swapping, swapping ? std::round(GetLodBiasOffset(dispatch.device) * STEPS) / STEPS : 0.f};
}

Mirror ChooseImmutable(const DeviceDispatch& dispatch, const Vk::Sampler& sampler)
{
   if (!dispatch.samplers)
      return nullptr;
   const Mirror mirror = GetSelection(dispatch).Choose(&sampler);
   std::scoped_lock lock(sampler.mutex);
   if (!sampler.immutable)
      sampler.immutable = mirror;
   return *sampler.immutable;
}

const Selection& Patch::Select()
{
   if (!std::exchange(selected, true) && dispatch.objects && dispatch.samplers)
      selection = Vulkan::GetSelection(dispatch);
   return selection;
}

std::span<const VkWriteDescriptorSet> Patch::GetWrites(std::span<const VkWriteDescriptorSet> game)
{
   const auto has_sampler = [](const VkWriteDescriptorSet& write) { return Vk::HasSampler(write.descriptorType); };
   if (std::ranges::none_of(game, has_sampler) || !Select().swapping)
      return game;
   std::vector<VkWriteDescriptorSet>& writes = GetCopies().writes;
   for (size_t i = 0; i < game.size(); i++)
   {
      const VkWriteDescriptorSet& write = game[i];
      if (!has_sampler(write))
         continue;
      VkDescriptorImageInfo* changed = nullptr;
      for (uint32_t j = 0; j < write.descriptorCount; j++)
      {
         const VkSampler chosen = selection.Choose(write.pImageInfo[j].sampler);
         if (chosen == write.pImageInfo[j].sampler)
            continue;
         if (!changed)
         {
            if (writes.empty())
               writes.assign(game.begin(), game.end());
            changed = copies->images.emplace_back(std::make_unique<VkDescriptorImageInfo[]>(write.descriptorCount)).get();
            std::copy_n(write.pImageInfo, write.descriptorCount, changed);
            writes[i].pImageInfo = changed;
         }
         changed[j].sampler = chosen;
      }
   }
   return writes.empty() ? game : writes;
}

const void* Patch::GetTemplateData(const Vk::UpdateTemplate& update_template, const void* game)
{
   if (std::ranges::none_of(update_template.entries, [](const VkDescriptorUpdateTemplateEntry& entry) { return Vk::HasSampler(entry.descriptorType); }) || !Select().swapping)
      return game;
   std::vector<std::byte>& data = GetCopies().data;
   data.resize(Vk::GetTemplateSize(update_template));
   std::memcpy(data.data(), game, data.size());
   for (const VkDescriptorUpdateTemplateEntry& entry : update_template.entries)
   {
      for (uint32_t i = 0; Vk::HasSampler(entry.descriptorType) && i < entry.descriptorCount; i++)
      {
         auto& written = *reinterpret_cast<VkDescriptorImageInfo*>(data.data() + entry.offset + i * entry.stride);
         written.sampler = selection.Choose(written.sampler);
      }
   }
   return data.data();
}

const VkDescriptorSetLayoutCreateInfo* Patch::GetSetLayout(const VkDescriptorSetLayoutCreateInfo& info)
{
   if (!Select().dispatch)
      return &info;
   Copies& changes = GetCopies();
   std::vector<VkDescriptorSetLayoutBinding>& bindings = changes.bindings;
   for (uint32_t i = 0; i < info.bindingCount; i++)
   {
      const VkDescriptorSetLayoutBinding& binding = info.pBindings[i];
      if (!Vk::HasSampler(binding.descriptorType) || !binding.pImmutableSamplers)
         continue;
      std::vector<VkSampler> chosen(binding.pImmutableSamplers, binding.pImmutableSamplers + binding.descriptorCount);
      bool changed = false;
      for (VkSampler& immutable : chosen)
      {
         const std::shared_ptr<const Vk::Sampler> found = selection.dispatch->objects->samplers.Find(immutable);
         const Mirror mirror = found ? ChooseImmutable(*selection.dispatch, *found) : nullptr;
         changed |= mirror != nullptr;
         immutable = GetHandle(mirror, immutable);
      }
      if (!changed)
         continue;
      if (bindings.empty())
         bindings.assign(info.pBindings, info.pBindings + info.bindingCount);
      bindings[i].pImmutableSamplers = changes.immutables.emplace_back(std::move(chosen)).data();
   }
   if (bindings.empty())
      return &info;
   changes.set_layout = info;
   changes.set_layout.pBindings = bindings.data();
   return &changes.set_layout;
}

std::span<const VkDescriptorSet> Patch::GetSets(VkCommandBuffer command_buffer, std::span<const VkDescriptorSet> game)
{
   if (!dispatch.objects || !dispatch.samplers)
      return game;
   for (size_t i = 0; i < game.size(); i++)
   {
      Vk::DescriptorSet* const set = dispatch.objects->sets.Get(game[i]);
      if (!set || !set->layout || !set->layout->has_samplers)
         continue;
      const std::shared_ptr<const Vk::DescriptorSet::Substitute> substitute = FindSubstitute(dispatch, game[i], set, Select());
      Vk::CommandBuffer* recorded = substitute ? Vk::FindCommandBuffer(dispatch, command_buffer) : nullptr;
      if (!recorded)
         continue;
      std::vector<VkDescriptorSet>& sets = GetCopies().sets;
      if (sets.empty())
         sets.assign(game.begin(), game.end());
      sets[i] = substitute->handle;
      // A loop over the same few sets keeps each once
      constexpr size_t LAST_KEPT = 16;
      const auto last = std::views::reverse(recorded->kept) | std::views::take(LAST_KEPT);
      if (std::ranges::none_of(last, [&](const std::shared_ptr<const void>& kept) { return kept == substitute; }))
         recorded->kept.push_back(substitute);
   }
   return copies && !copies->sets.empty() ? copies->sets : game;
}

const VkDescriptorGetInfoEXT* Patch::GetDescriptor(const VkDescriptorGetInfoEXT& info)
{
   const VkSampler* game = nullptr;
   if (info.type == VK_DESCRIPTOR_TYPE_SAMPLER)
      game = info.data.pSampler;
   else if (info.type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER && info.data.pCombinedImageSampler)
      game = &info.data.pCombinedImageSampler->sampler;
   const std::shared_ptr<const Vk::Sampler> found = game && Select().swapping ? dispatch.objects->samplers.Find(*game) : nullptr;
   const Mirror mirror = selection.Choose(found.get());
   if (!mirror)
      return &info;
   Copies& changes = GetCopies();
   VkDescriptorGetInfoEXT& descriptor = changes.descriptor;
   descriptor = info;
   if (info.type == VK_DESCRIPTOR_TYPE_SAMPLER)
   {
      changes.sampler = mirror->handle;
      descriptor.data.pSampler = &changes.sampler;
      return &descriptor;
   }
   changes.image = *info.data.pCombinedImageSampler;
   changes.image.sampler = mirror->handle;
   descriptor.data.pCombinedImageSampler = &changes.image;
   return &descriptor;
}

const VkSamplerCreateInfo* Patch::GetSamplers(std::span<const VkSamplerCreateInfo> game)
{
   if (!Select().swapping)
      return game.data();
   std::vector<VkSamplerCreateInfo>& samplers = GetCopies().samplers;
   for (size_t i = 0; i < game.size(); i++)
   {
      const std::optional<VkSamplerCreateInfo> mirror = game[i].pNext ? std::nullopt : GetMirrorInfo(*selection.dispatch->samplers, game[i], selection.offset);
      if (!mirror)
         continue;
      if (samplers.empty())
         samplers.assign(game.begin(), game.end());
      samplers[i] = *mirror;
   }
   return samplers.empty() ? game.data() : samplers.data();
}

const VkBindDescriptorSetsInfoKHR* Patch::GetSets(VkCommandBuffer command_buffer, const VkBindDescriptorSetsInfoKHR& info)
{
   bind = info;
   bind.pDescriptorSets = GetSets(command_buffer, {info.pDescriptorSets, info.descriptorSetCount}).data();
   return &bind;
}

const VkPushDescriptorSetInfoKHR* Patch::GetPush(const VkPushDescriptorSetInfoKHR& info)
{
   push = info;
   push.pDescriptorWrites = GetWrites({info.pDescriptorWrites, info.descriptorWriteCount}).data();
   return &push;
}

void AddLayoutCopy(const DeviceDispatch& dispatch, Vk::SetLayout& layout, const VkDescriptorSetLayoutCreateInfo& info)
{
   const std::span bindings(info.pBindings, info.bindingCount);
   layout.has_samplers = std::ranges::any_of(bindings, [](const VkDescriptorSetLayoutBinding& binding) { return Vk::HasSampler(binding.descriptorType) && !binding.pImmutableSamplers; });
   std::shared_ptr<Resources::Vulkan::Owner> owner = dispatch.samplers && layout.has_samplers ? dispatch.samplers->owner : nullptr;
   // Draw::Vulkan::DrawOriginal changes any set, the debug draw freezes the inputs of any, and any can have an image that is made again
#if DEVELOPMENT
   constexpr bool copies_all = true;
#else
   const bool copies_all = dispatch.objects->restores;
#endif
   if (!owner && dispatch.textures && copies_all)
      owner = Database::Vulkan::GetOwner(dispatch);
   if (!owner && dispatch.live_upgrades)
      owner = Upgrade::Vulkan::Live::GetOwner(dispatch);
   if (!owner || info.flags != 0)
      return;
   // Flags of its bindings, and what isn't followed of the others
   if (info.pNext || std::ranges::any_of(bindings, [](const VkDescriptorSetLayoutBinding& binding) { return binding.descriptorType > VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT; }))
      return;
   Hooks::Scope::Guard scope;
   VkDescriptorSetLayout copy = VK_NULL_HANDLE;
   if (dispatch.functions.CreateDescriptorSetLayout(dispatch.device, &info, nullptr, &copy) != VK_SUCCESS)
      return;
   layout.copy = copy;
   layout.owned = std::make_shared<Resources::Vulkan::Owned>(std::move(owner), &Hooks::Vulkan::DeviceFunctions::DestroyDescriptorSetLayout, copy);
   for (const VkDescriptorSetLayoutBinding& binding : bindings)
   {
      if (binding.descriptorCount > 0)
         layout.pool_sizes.push_back({binding.descriptorType, binding.descriptorCount});
   }
}

Stats GetStats(const DeviceDispatch& dispatch)
{
   return dispatch.samplers ? Stats{dispatch.samplers->samplers, dispatch.samplers->sets} : Stats();
}
} // namespace Vulkan
} // namespace Samplers
} // namespace Resources
} // namespace Luma
