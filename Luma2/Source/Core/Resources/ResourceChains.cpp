#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceKeys.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <charconv>
#include <string>

#include "Game/GameRegistry.hpp"
#include "Log/Log.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Utils/DXGI/DXGIFormat.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Resources {
namespace Chains {
namespace {
Options options;
std::atomic<uint8_t> active_mode = uint8_t(Mode::None);
std::atomic<uint32_t> direct_propagations = 0;
std::atomic<uint32_t> indirect_propagations = 0;
std::atomic<int32_t> deferred_queued = 0;

constexpr std::array<std::string_view, 3> MODE_LABELS = {"Off", "Direct", "Direct & Indirect"};

const std::array SETTINGS = {
   Settings::Setting{
      .key = Resources::Keys::CHAINS.key,
      .label = "Upgrade Chains",
      .tooltip = "Propagates texture mirrors across copies (Direct) or also across draws and dispatches reading a mirror (Direct & Indirect). On Vulkan from the "
                 "next time the game makes the texture, at the latest with its next start.",
      .section = Settings::Section::Resources,
      .visibility = Settings::Visibility::Development,
      .default_value = 0,
      .enum_labels = MODE_LABELS,
      .is_visible = [] { return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12, Api::Vulkan}) && IsNeeded(); },
   },
#if DEVELOPMENT
   Settings::Setting{
      .key = Resources::Keys::UPGRADE_SHADERS.key,
      .label = "Upgraded Shader Outputs",
      .tooltip = "Shaders whose outputs are upgraded whatever the rules say: hashes with commas, each with the render target's slot after a colon when it isn't "
                 "the first (0x12345678, 0x9ABCDEF0:1), or with a u and what a compute shader writes (0x12345678:u0), which is a storage image's binding on "
                 "Vulkan. On Vulkan from the next time the game makes the texture, at the latest with its next start.",
      .section = Settings::Section::Resources,
      .visibility = Settings::Visibility::Development,
      .default_value = std::string(),
      .requires_restart = Settings::ChangedSinceLaunch,
      .is_visible = [] { return Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12, Api::Vulkan}); },
   },
#endif
};
} // namespace

void Register()
{
   Settings::Register(SETTINGS, Settings::Kind::Luma);
   Settings::AddChangeListener([](const Settings::Setting& setting, const Settings::Value& value) {
      if (setting.key == Resources::Keys::CHAINS.key)
         active_mode.store(uint8_t(std::clamp(std::get<int32_t>(value), 0, 2)), std::memory_order_relaxed);
   });
}

void SetOptions(const Options& value)
{
   options = value;
   active_mode.store(uint8_t(options.mode), std::memory_order_relaxed);
   Settings::SetDefault(Resources::Keys::CHAINS, int32_t(options.mode));
}

#if DEVELOPMENT
void AddDevelopmentSeeds()
{
   // What the setting turns on has to be hooked
   options.mode = std::max(options.mode, GetMode());
   const std::string shaders = Settings::Get(Resources::Keys::UPGRADE_SHADERS);
   for (const std::string_view name : Utils::Strings::SplitList(shaders))
   {
      std::string_view text = name;
      if (text.starts_with("0x"))
         text.remove_prefix(2);
      uint32_t hash = 0;
      uint8_t slot = 0;
      const char* const last = text.data() + text.size();
      std::from_chars_result result = std::from_chars(text.data(), last, hash, 16);
      bool writes = false;
      if (result.ec == std::errc() && result.ptr != last && *result.ptr == ':')
      {
         const char* const digits = result.ptr + 1;
         writes = digits != last && *digits == 'u';
         result = std::from_chars(digits + writes, last, slot);
      }
      if (result.ec != std::errc() || result.ptr != last || (!writes && slot >= D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT))
      {
         Log::Warning("Upgrades: {} isn't a shader's hash and slot ({})", name, Resources::Keys::UPGRADE_SHADERS.key);
         continue;
      }
      (writes ? options.seeds[hash].uav_slots : options.seeds[hash].rtv_slots).push_back(slot);
      Log::Info("Upgrades: what 0x{:08X} {} slot {} too, as {} asks", hash, writes ? "writes to" : "draws to", slot, Resources::Keys::UPGRADE_SHADERS.key);
   }
}
#endif

const Options& GetOptions()
{
   return options;
}

Mode GetMode()
{
   return Mode(active_mode.load(std::memory_order_relaxed));
}

bool IsNeeded()
{
   return options.mode != Mode::None || !options.seeds.empty();
}

const Seed* FindSeed(uint32_t shader_hash)
{
   if (options.seeds.empty())
      return nullptr;
   auto it = options.seeds.find(shader_hash);
   if (it == options.seeds.end() && !options.seeds.empty())
   {
      if (const uint32_t key_hash = Shaders::DxvkBindings::GetKeyHash(shader_hash))
         it = options.seeds.find(key_hash);
   }
   return it != options.seeds.end() ? &it->second : nullptr;
}

bool HasScaleSeeds()
{
   return std::ranges::any_of(options.seeds, [](const auto& pair) { return pair.second.scale; });
}

bool CanPropagate(const Upgrade::TextureInfo& source, const Upgrade::TextureInfo& target, uint32_t aspect_ratio_pixel_threshold)
{
   if (target.dimension != Upgrade::Dimension::Texture2D || !target.gpu_only)
      return false;
   if (Utils::Format::DXGI::AreCopyCompatible(source.format, target.format))
      return false;
   if (Utils::Format::DXGI::IsInteger(target.format))
      return false;
   if (Utils::Format::DXGI::IsRgba(source.format, true) != Utils::Format::DXGI::IsRgba(target.format, true))
      return false;
   if (source.width == 0 || source.height == 0 || target.width == 0 || target.height == 0)
      return false;
   if (source.width == target.width && source.height == target.height && source.depth_or_layers == target.depth_or_layers)
      return true;
   if (source.dimension != Upgrade::Dimension::Texture2D || target.depth_or_layers != 1 || target.cube || (target.width == 1 && target.height == 1))
      return false;
   const float threshold = float(aspect_ratio_pixel_threshold);
   const float width = float(target.width);
   const float height = float(target.height);
   const float min_ratio = target.width <= target.height ? (width - threshold) / height : width / (height + threshold);
   const float max_ratio = target.width <= target.height ? (width + threshold) / height : width / (height - threshold);
   const float source_ratio = float(source.width) / float(source.height);
   return source_ratio >= min_ratio - FLT_EPSILON && source_ratio <= max_ratio + FLT_EPSILON;
}

DXGI_FORMAT GetPropagatedFormat(DXGI_FORMAT source, DXGI_FORMAT target)
{
   using namespace Utils::Format::DXGI;
   const auto is_wide_float = [](DXGI_FORMAT format) { return GetEncoding(format) == Encoding::SFloat && GetBitsPerPixel(format) >= 64; };
   if (is_wide_float(target) && (!is_wide_float(source) || GetBitsPerPixel(target) >= GetBitsPerPixel(source)))
      return target;
   // No alpha and no negative values
   return source == DXGI_FORMAT_R11G11B10_FLOAT ? DXGI_FORMAT_R16G16B16A16_FLOAT : source;
}

std::string_view GetModeName(Mode mode)
{
   switch (mode)
   {
   case Mode::Direct: return "Direct";
   case Mode::DirectAndIndirect: return "Direct & Indirect";
   default: return "Off";
   }
}

std::string_view GetOriginName(OriginKind kind)
{
   switch (kind)
   {
   case OriginKind::Rule: return "Rule";
   case OriginKind::CustomDimensions: return "CustomDim";
   case OriginKind::Seed: return "Seed";
   case OriginKind::DirectChain: return "DirectChain";
   case OriginKind::IndirectChain: return "IndirectChain";
   default: return "Unknown";
   }
}

Hooks::D3D11::Functions GetD3D11Functions()
{
   using enum Hooks::D3D11::Function;
   Hooks::D3D11::Functions functions;
   if (!IsNeeded())
      return functions;
   if (options.mode >= Mode::DirectAndIndirect || !options.seeds.empty())
   {
      for (const Hooks::D3D11::Function function : {CreatePixelShader, CreateComputeShader, PSSetShader, CSSetShader, Draw, DrawInstanced, DrawIndexed,
              DrawIndexedInstanced, DrawAuto, DrawInstancedIndirect, DrawIndexedInstancedIndirect, Dispatch, DispatchIndirect, ClearState, FinishCommandList,
              ExecuteCommandList})
         functions.set(size_t(function));
   }
   return functions;
}

Hooks::D3D12::Functions GetD3D12Functions()
{
   using enum Hooks::D3D12::Function;
   Hooks::D3D12::Functions functions;
   if (!IsNeeded())
      return functions;
   if (options.mode >= Mode::DirectAndIndirect || !options.seeds.empty())
   {
      for (const Hooks::D3D12::Function function : {CreatePipelineState, SetPipelineState, Draw, Dispatch, ExecuteIndirect, Reset, ClearState, ResourceBarrier})
         functions.set(size_t(function));
   }
   return functions;
}

bool NeedsVulkanCalls()
{
   return options.mode >= Mode::DirectAndIndirect || std::ranges::any_of(options.seeds, [](const auto& seed) { return !seed.second.uav_slots.empty(); });
}

void CountDirectPropagation()
{
   direct_propagations.fetch_add(1, std::memory_order_relaxed);
}

void CountIndirectPropagation()
{
   indirect_propagations.fetch_add(1, std::memory_order_relaxed);
}

void CountDeferredQueued(int32_t delta)
{
   deferred_queued.fetch_add(delta, std::memory_order_relaxed);
}

Stats GetStats()
{
   return {
      .mode = GetMode(),
      .seeds = uint32_t(options.seeds.size()),
      .direct_propagations = direct_propagations.load(std::memory_order_relaxed),
      .indirect_propagations = indirect_propagations.load(std::memory_order_relaxed),
      .deferred_queued = uint32_t(std::max<int32_t>(deferred_queued.load(std::memory_order_relaxed), 0)),
   };
}
} // namespace Chains
} // namespace Resources
} // namespace Luma
