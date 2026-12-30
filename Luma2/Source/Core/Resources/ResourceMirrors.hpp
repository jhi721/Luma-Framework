#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Hooks/HookFunctions.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma {
namespace Resources {
namespace Mirrors {
struct Stats
{
   uint32_t mirrors = 0;
   uint64_t bytes = 0;
   uint32_t views = 0;
   // Upgrade::Method::InPlace textures, and the bytes the mirrors they don't have would have taken
   uint32_t in_place = 0;
   uint64_t in_place_saved_bytes = 0;
   // Of those, the ones whose size was upgraded too (custom dimensions)
   uint32_t in_place_resized = 0;
};

struct MirrorSummary
{
   Upgrade::TextureInfo original_info;
   Upgrade::TextureInfo mirror_info;
   Chains::Origin origin = {};
   bool is_scaled = false;
   bool pending = false;
};

#if DEVELOPMENT
struct Info
{
   std::string original;
   std::string debug_name;
   Upgrade::TextureInfo original_desc;
   Upgrade::TextureInfo mirror_desc;
   Chains::Origin origin = {};
   bool is_scaled = false;
   uint64_t frame = 0;
};
#endif

// From a mirror (or its view) to the game's, null once the game destroyed it: Luma's stays bound without it
template <typename Object>
struct OriginalLink
{
   std::atomic<Object*> original = nullptr;
};

// On the original
template <typename Object>
struct OriginalLinkOwner
{
   std::shared_ptr<OriginalLink<Object>> link;

   ~OriginalLinkOwner() { link->original = nullptr; }
};

// On its mirrors, also the ones another replaced
template <typename Object>
struct OriginalState
{
   static constexpr bool RARE_STATE = true; // Of the objects a game binds
   static constexpr size_t CACHE_SIZE = 64;

   std::shared_ptr<OriginalLink<Object>> link;
};

template <typename Object>
void LinkOriginal(Object* mirror, Object* original)
{
   const OriginalLinkOwner<Object>* owner = Hooks::Lifetime::GetOrCreateState<OriginalLinkOwner<Object>>(original, [original] {
      auto link = std::make_shared<OriginalLink<Object>>();
      link->original = original;
      return new OriginalLinkOwner<Object>{std::move(link)};
   });
   if (owner)
      Hooks::Lifetime::SetState<OriginalState<Object>>(mirror, owner->link);
}

template <typename Object>
Object* FindLinkedOriginal(Object* mirror)
{
   const auto* state = Hooks::Lifetime::GetStateCached<OriginalState<Object>>(mirror);
   return state ? state->link->original.load() : nullptr;
}

enum class CopyAction : uint8_t
{
   Original,
   DirectMirrorCopy,
   NeedsConvertingCopy,
};

template <typename Resource>
struct CopyPlan
{
   CopyAction action = CopyAction::Original;
   Resource* destination = nullptr;
   Resource* source = nullptr;
   bool destination_mirrored = false;
   bool source_mirrored = false;
};

void Register();
bool IsSupported();
#if DEVELOPMENT
// The setting's formats go in the rules, before the hooks are installed. On Vulkan alone a change of it does too.
void AddDevelopmentFormats();
#endif
bool IsNeeded();
bool IsSwapping();
// The "Texture Upgrades" setting alone
bool AreUpgradesOn();
// Whether the textures themselves are upgraded, by the rules or because it's Vulkan's only way
bool UsesInPlace();
bool HasAnyMirrors();
Hooks::D3D11::Functions GetD3D11Functions();
Hooks::D3D12::Functions GetD3D12Functions();
Hooks::Vulkan::Functions GetVulkanFunctions();

Stats GetStats();
void CountMirror(int32_t count, int64_t bytes);
void CountInPlace(int32_t count, int64_t saved_bytes, bool resized);
bool HasAnyInPlace();
// Vulkan: the images that can't follow a change of the settings while the game runs
void SetImagesBehind(uint32_t count);
bool HasAnyResizedInPlace();
void CountView(int32_t count);
void LogCreationFailure(std::string_view what, HRESULT result);
uint64_t EstimateBytes(const Upgrade::TextureInfo& info);
DXGI_FORMAT GetResolveFormat(DXGI_FORMAT game_format, DXGI_FORMAT original_format, DXGI_FORMAT mirror_format);

#if DEVELOPMENT
void AddInfo(const void* original, Info info);
void RemoveInfo(const void* original);
std::vector<Info> GetInfos();
#endif

template <typename Resource, typename OwnedResource>
struct MirrorState
{
   static constexpr bool RARE_STATE = true; // Of the objects a game binds
   static constexpr size_t CACHE_SIZE = 64;

   OwnedResource mirror;
   Upgrade::TextureInfo original_info;
   Upgrade::TextureInfo info;
   Chains::Origin origin = {};
   int64_t bytes = 0;
   Resource* original = nullptr;
   uint64_t generation = 0;
   bool is_scaled = false;
   bool was_rule_mirror = false;

   ~MirrorState()
   {
      CountMirror(-1, -bytes);
      if (is_scaled)
         Scaling::CountScaledMirror(-1);
#if DEVELOPMENT
      RemoveInfo(original);
#endif
   }
};

// A texture upgraded in place: its own desc is `info`, the game asked for `original_info` (another format, and with custom dimensions
// another width, height and mip count)
struct InPlaceState
{
   static constexpr bool RARE_STATE = true; // Of the objects a game binds
   static constexpr size_t CACHE_SIZE = 64;

   Upgrade::TextureInfo original_info;
   Upgrade::TextureInfo info;
   int64_t saved_bytes = 0;
   bool resized = false;

   ~InPlaceState() { CountInPlace(-1, -saved_bytes, resized); }
};

template <typename Resource>
void AttachInPlace(Resource* texture, const Upgrade::TextureInfo& original_info, const Upgrade::TextureInfo& info)
{
   const int64_t saved = int64_t(EstimateBytes(info));
   const bool resized = info.width != original_info.width || info.height != original_info.height || info.levels != original_info.levels;
   // Counted before SetState so a failed attach uncounts on destruction
   CountInPlace(1, saved, resized);
   Hooks::Lifetime::SetState<InPlaceState>(texture, original_info, info, saved, resized);
}

template <typename Resource>
const InPlaceState* FindInPlace(Resource* resource)
{
   if (!resource || !HasAnyInPlace())
      return nullptr;
   return Hooks::Lifetime::GetStateCached<InPlaceState>(resource);
}

inline Math::float2 GetInPlaceScale(const InPlaceState* state)
{
   if (!state || !state->resized)
      return {1.f, 1.f};
   return {float(state->info.width) / float(std::max(state->original_info.width, 1u)),
      float(state->info.height) / float(std::max(state->original_info.height, 1u))};
}

template <typename Resource>
const Upgrade::TextureInfo* FindSpoofedDesc(Resource* resource)
{
   if (!Upgrade::GetRules().spoof_description)
      return nullptr;
   const InPlaceState* state = FindInPlace(resource);
   return state ? &state->original_info : nullptr;
}

template <typename Resource, typename OwnedResource>
void AttachMirror(Resource* original, OwnedResource mirror, const Upgrade::TextureInfo& original_info, const Upgrade::TextureInfo& mirror_info,
   Chains::Origin origin = {}, uint64_t generation = 0, bool was_rule_mirror = false)
{
   const int64_t bytes = int64_t(EstimateBytes(mirror_info));
   const bool scaled = mirror_info.width != original_info.width || mirror_info.height != original_info.height;
   LinkOriginal<Resource>(mirror.Get(), original);
   // Count before attachment: a failed SetState destroys the state and rolls these counters back.
   CountMirror(1, bytes);
   if (scaled)
      Scaling::CountScaledMirror(1);
   if (!Hooks::Lifetime::SetState<MirrorState<Resource, OwnedResource>>(original, std::move(mirror), original_info, mirror_info, origin, bytes, original,
          generation, scaled, was_rule_mirror))
      return;
#if DEVELOPMENT
   AddInfo(original, {.original = std::format("0x{:X}", reinterpret_cast<uintptr_t>(original)), .original_desc = original_info, .mirror_desc = mirror_info, .origin = origin, .is_scaled = scaled, .frame = Shaders::GetFrame()});
#endif
}

template <typename OwnedResource, typename Resource>
const MirrorState<Resource, OwnedResource>* FindMirrorState(Resource* resource)
{
   if (!resource || !HasAnyMirrors())
      return nullptr;
   return Hooks::Lifetime::GetStateCached<MirrorState<Resource, OwnedResource>>(resource);
}

template <typename OwnedResource, typename Resource>
Resource* FindMirror(Resource* resource)
{
   const auto* state = FindMirrorState<OwnedResource>(resource);
   return state ? state->mirror.Get() : nullptr;
}

// The rules made it, or the one it replaced: the texture gets it back when a scaled one goes
template <typename Resource, typename OwnedResource>
bool IsRuleMirror(const MirrorState<Resource, OwnedResource>& state)
{
   return state.was_rule_mirror || state.origin.kind == Chains::OriginKind::Rule || state.origin.kind == Chains::OriginKind::CustomDimensions;
}

// What the rules make of a texture that had a rule's mirror. Forced when they don't match it now: it had one already, and Luma's back buffer has one without matching them.
inline std::optional<Upgrade::UpgradeInfo> GetRestoredUpgrade(const Upgrade::TextureInfo& original, const Upgrade::FrameState& frame_state)
{
   Upgrade::UpgradeOptions options = {.allow_writable_sr = Chains::GetMode() >= Chains::Mode::Direct, .mirror = true};
   if (const std::optional<Upgrade::UpgradeInfo> upgrade = Upgrade::GetUpgradeInfo(original, frame_state, options))
      return upgrade;
   options.force_format = true;
   return Upgrade::GetUpgradeInfo(original, frame_state, options);
}

// One of a rule's custom dimensions, which are still the ones the texture gets: the scaling isn't what sized it
template <typename Resource, typename OwnedResource>
bool KeepsCustomDimensions(const MirrorState<Resource, OwnedResource>& state, const Upgrade::FrameState& frame_state)
{
   if (state.origin.kind != Chains::OriginKind::CustomDimensions)
      return false;
   const std::optional<Upgrade::UpgradeInfo> upgrade = GetRestoredUpgrade(state.original_info, frame_state);
   return upgrade && upgrade->resized && upgrade->upgraded.width == state.info.width && upgrade->upgraded.height == state.info.height;
}

template <typename Resource, typename OwnedResource>
Math::float2 GetMirrorScale(const MirrorState<Resource, OwnedResource>* state)
{
   if (!state || !state->is_scaled)
      return {1.f, 1.f};
   return {float(state->info.width) / float(std::max(state->original_info.width, 1u)), float(state->info.height) / float(std::max(state->original_info.height, 1u))};
}

template <typename Resource>
Resource* FindOriginal(Resource* mirror)
{
   if (!mirror || !HasAnyMirrors())
      return nullptr;
   return FindLinkedOriginal(mirror);
}

template <typename Resource, typename GetFormatFn>
CopyPlan<Resource> PlanCopy(Resource* destination, Resource* source, Resource* (*get_mirror)(Resource*), GetFormatFn&& get_format)
{
   if (!HasAnyMirrors())
      return {};
   Resource* mirror_dst = destination ? get_mirror(destination) : nullptr;
   Resource* mirror_src = source ? get_mirror(source) : nullptr;
   if (!mirror_dst && !mirror_src)
      return {};
   Resource* final_dst = mirror_dst ? mirror_dst : destination;
   Resource* final_src = mirror_src ? mirror_src : source;
   const bool compatible = final_dst && final_src && Utils::Format::DXGI::AreCopyCompatible(get_format(final_dst), get_format(final_src));
   return {
      .action = compatible ? CopyAction::DirectMirrorCopy : CopyAction::NeedsConvertingCopy,
      .destination = final_dst,
      .source = final_src,
      .destination_mirrored = mirror_dst != nullptr,
      .source_mirrored = mirror_src != nullptr,
   };
}
} // namespace Mirrors
} // namespace Resources
} // namespace Luma
