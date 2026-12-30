#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "Settings/Settings.hpp"
#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderDxvkKey.hpp"

struct ID3D11DeviceContext;
struct ID3D12GraphicsCommandList;
struct VkCommandBuffer_T;

namespace Luma {
namespace Shaders {
// A shader of a game that runs on DXVK, wherever a hash is given (draw callbacks, redirects, names, seeds): its key, as the trace and shader_list
// show it. The hash of its SPIR-V changes with DXVK's version, the GPU and the game's state, the key doesn't: "fs.<32 digits>" from DXVK 3.0 on
// (D3D9's differ per GPU vendor), "FS_<40 digits>" before it.
consteval uint32_t HashKey(std::string_view key)
{
   if (key.empty() || DxvkKey::Match(key) != key.size())
      throw "not a key of DXVK's";
   return DxvkKey::GetHash(key);
}

// Any thread: the same of a shader whose hash a callback was given, to compare with HashKey. 0 for one that isn't DXVK's.
uint32_t GetKeyHash(uint32_t hash);
} // namespace Shaders
} // namespace Luma

namespace Luma {
namespace Shaders {
namespace Defines {
// A game's own define. Its key ("Defines.<name>"), category and source are generated.
struct Definition
{
   std::string_view name; // As the shaders read it, global to the compiler: a name registered twice is refused
   std::string_view label; // The name when empty
   std::string_view tooltip;
   Settings::Value default_value = 0; // An int32_t or a bool
   std::optional<Settings::Range> range;
   Settings::Visibility visibility = Settings::Visibility::Release;
};

// Init only. False, registering nothing, for a value that isn't an int or a bool, or a name already registered. The strings are
// copied.
bool Add(const Definition& definition);
// Init only: a define's default, which users can still change. False, with a warning once per name, for a define this build doesn't
// have (a Development one in another build) or a value of another type.
bool SetDefault(std::string_view key, std::string_view name, const Settings::Value& value);

template <typename T, typename U>
   requires std::same_as<T, U>
bool SetDefault(const Id<T>& define, U value)
{
   return SetDefault(define.key, define.name, Settings::Value(std::move(value)));
}
} // namespace Defines
} // namespace Shaders
} // namespace Luma

namespace Luma {
namespace Shaders {
namespace Database {
// Init only: names game shaders in the dev tools. The span and string must outlive Luma (static arrays, literals).
void SetDebugName(std::string_view name, std::span<const uint32_t> hashes);
} // namespace Database
} // namespace Shaders
} // namespace Luma

namespace Luma {
namespace Shaders {
namespace Files {
// Init only: the hashes a "<name>_0x########.ps_5_0.hlsl" replacement file stands for. The span and string must outlive Luma.
void AddRedirect(std::string_view name, std::span<const uint32_t> hashes);

// A program of one of Luma's own shader files that "Luma_<Name>.<target>.hlsl" can't name: several entry points or defines in one file
struct CustomShader
{
   std::string_view name; // In Resources::Database, without "Luma_"
   std::string_view file; // From the Shaders root: "Core/Luma_SMAA.hlsl"
   std::string_view target; // "ps_5_0"
   std::string_view entry = "main";
   std::span<const std::pair<std::string_view, std::string_view>> defines = {};
};

// Init only, before Start. The strings are copied. Only what a game or module uses is worth registering: each one is compiled.
void AddCustom(const CustomShader& shader);
} // namespace Files
} // namespace Shaders
} // namespace Luma

namespace Luma {
namespace Shaders {
namespace Variants {
// The game's shader back on `stage` in place of its variant, until the game binds another. Nothing on a stage without a variant.
void UseOriginal(ID3D11DeviceContext* context, ShaderStage stage);
// D3D12 can't put one stage back: the game's whole pipeline is bound, until the game binds another
void UseOriginal(ID3D12GraphicsCommandList* command_list);
// Nor can Vulkan: the whole pipeline that has `stage`, graphics or compute. On the thread that records the command buffer.
void UseOriginal(VkCommandBuffer_T* command_buffer, ShaderStage stage);
} // namespace Variants
} // namespace Shaders
} // namespace Luma

namespace Luma {
namespace Shaders {
namespace Patching {
// A game's bytecode patch: `code` is the program's instructions
// (Container::GetProgramCode), `container` the whole shader. The new instructions, or nothing to leave the shader as it is.
// Luma puts them back in the container and signs it. For Vulkan both are the whole SPIR-V module, and so is the result. One with several
// entry points comes once per stage, until it's patched.
using BytecodePatcher = std::optional<std::vector<uint8_t>> (*)(ShaderStage stage, uint32_t hash, std::span<const uint8_t> code, std::span<const uint8_t> container);

// The same for the shaders of Vulkan's ray tracing pipelines, which have no variants: `code` is the module as Luma creates it, with its own changes
// already in it, `hash` that of the game's.
using RayTracingPatcher = std::optional<std::vector<uint32_t>> (*)(uint32_t hash, std::span<const uint32_t> code);

// Game::Options::patching: fixed for the process
struct Options
{
   // In the game's creation call, so the patch is there before the shader's first bind
   BytecodePatcher patch_sync = nullptr;
   // On a job, after the creation
   BytecodePatcher patch_async = nullptr;
   // In the creation call of the module. For good: there's no going back to the game's own while the game runs.
   RayTracingPatcher patch_ray_tracing = nullptr;
};

enum class Mode : uint8_t
{
   Async,
   Sync,
};

// Init only. Identities are copied and match [Recipes]: "SM5/PS/example.recipe.yml" for a game, "Global/..." for Core. Without the model
// ("PS/example.recipe.yml", "Global/PS/...") they mean the files of that name of every model, of which the game's API picks its own.
// Global recipes require explicit opt-in, independent of their default and mode. Saved settings override the default.
void UseGlobalRecipe(std::string_view identity);
void SetRecipeDefaultEnabled(std::string_view identity, bool enabled);
// Async by default. Sync runs at creation. Mixed chains run again in full order on a worker, as do reloads.
void SetRecipeMode(std::string_view identity, Mode mode);
} // namespace Patching
} // namespace Shaders
} // namespace Luma
