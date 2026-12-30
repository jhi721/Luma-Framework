#include "Shaders/ShaderPatching.hpp"
#include "Shaders/ShaderKeys.hpp"

#include <algorithm>
#include <atomic>
#include <deque>
#include <expected>
#include <format>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#if LUMA_USE_DXP
#include <dxp/RecipeReport.hpp>
#include <dxp/Version.hpp>
#include <dxp/sm5/Recipe.hpp>
#ifdef _WIN64
#include <dxp/sm6/Recipe.hpp>
#endif
// From DXP 0.14 on: with an older one Luma patches D3D's shaders only
#if __has_include(<dxp/spirv/Recipe.hpp>)
#include <dxp/spirv/Recipe.hpp>
#define LUMA_HAS_SPIRV_RECIPES 1
#endif
#endif

#include "Game/GameRegistry.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "Shaders/ShaderCache.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderInvariants.hpp"
#include "Shaders/ShaderSpirv.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Shaders/Vulkan/VulkanPatchCheck.hpp"
#include "System/JobQueue.hpp"
#include "System/Paths.hpp"
#include "Utils/Debug.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Json.hpp"
#include "Log/Log.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Shaders {
namespace Patching {
// The patch index in the cache, by patch key. Not in an anonymous namespace: glaze can't reflect types with internal linkage.
struct IndexBinding
{
   std::string handle;
   std::string kind;
   uint32_t slot = 0;
   uint32_t space = 0;
};

struct IndexEntry
{
   bool modified = false;
   std::vector<std::string> recipes;
   std::vector<IndexBinding> bindings;
   // SPIR-V: those the recipes added
   std::vector<std::string> capabilities;
   std::vector<std::string> extensions;
};

namespace {
// The env variable a recipe takes Luma's space from (DXP's docs/sm51_upgrade.md)
constexpr std::string_view LUMA_SPACE = "LUMA_SPACE";
Options options;
// Written only by Game::Init, before Register.
std::unordered_set<std::string> global_recipes;

struct RecipeOptions
{
   std::optional<bool> default_enabled;
   Mode mode = Mode::Async;
};

std::unordered_map<std::string, RecipeOptions> recipe_options;
bool has_sync_recipes = false;
bool needed = false;
bool has_spirv_recipes = false; // Or, in Development builds, may get some while the game runs
std::atomic<bool> loaded = true;

#if DEVELOPMENT || TEST
std::string GetDumpName(const Database::Shader& shader, std::span<const uint8_t> bytecode)
{
   return std::format("0x{:08X}.patched{}{}.{}", shader.hash, shader.target.empty() ? "" : ".", shader.target, Spirv::IsSpirv(bytecode) ? "spv" : "cso");
}

// The patched shader next to the game's dumps
void Dump(const Database::Shader& shader, std::span<const uint8_t> bytecode)
{
   if (!Settings::Get(Shaders::Keys::DUMP_SHADERS))
      return;
   const std::filesystem::path directory = System::Paths::GetShaderDump();
   std::error_code error;
   std::filesystem::create_directories(directory, error);
   std::ofstream stream(directory / GetDumpName(shader, bytecode), std::ios::binary | std::ios::trunc);
   stream.write(reinterpret_cast<const char*>(bytecode.data()), std::streamsize(bytecode.size()));
}
#endif

// The game's bytecode patch on `shader`, whose code is `bytecode`: its container with the new instructions, empty if the game left it as it is
std::vector<uint8_t> RunCallback(BytecodePatcher patcher, const Database::Shader& shader, std::span<const uint8_t> bytecode)
{
   if (Spirv::IsSpirv(bytecode))
   {
      std::optional<std::vector<uint8_t>> patched = patcher(shader.stage, shader.hash, bytecode, bytecode);
      // A module with several entry points is offered as each of its stages, until the game patches it
      for (size_t i = 0; !patched && i < STAGE_COUNT; i++)
      {
         if (const ShaderStage stage = ShaderStage(i); stage != shader.stage && shader.stages.Has(stage))
            patched = patcher(stage, shader.hash, bytecode, bytecode);
      }
      if (!patched || Spirv::IsSpirv(*patched))
         return std::move(patched).value_or(std::vector<uint8_t>());
      Log::Error("Shaders: the game's patch of 0x{:08X} isn't a SPIR-V module, it's ignored", shader.hash);
      return {};
   }
   const std::span<const uint8_t> code = Container::GetProgramCode(bytecode);
   if (code.empty())
      return {};
   const std::optional<std::vector<uint8_t>> patched = patcher(shader.stage, shader.hash, code, bytecode);
   if (!patched)
      return {};
   std::vector<uint8_t> container = Container::ReplaceProgramCode(bytecode, *patched);
   if (container.empty())
      Log::Error("Shaders: the game's patch of 0x{:08X} isn't a whole number of tokens, it's ignored", shader.hash);
   return container;
}

// Where the API has the bindings Luma adds: D3D12's space, Vulkan's descriptor set. D3D11 keeps SM5.0, which has no spaces.
uint32_t GetLumaSpace(Api api)
{
   switch (api)
   {
   case Api::D3D12: return Resources::Bindings::GetOptions().d3d12_space;
   case Api::Vulkan: return Resources::Bindings::VULKAN_SET;
   default: return 0;
   }
}

#if LUMA_USE_DXP
enum class ShaderModel : uint8_t
{
   Sm5,
   Sm6,
   Spirv,
};

// Also the name of its folder in Recipes
constexpr std::string_view GetModelName(ShaderModel model)
{
   switch (model)
   {
   case ShaderModel::Sm5: return "SM5";
   case ShaderModel::Sm6: return "SM6";
   default: return "SPIRV";
   }
}

using ParsedRecipe = std::variant<std::shared_ptr<const dxp::sm5::Recipe>
#ifdef _WIN64
   ,
   std::shared_ptr<const dxp::sm6::Recipe>
#endif
#ifdef LUMA_HAS_SPIRV_RECIPES
   ,
   std::shared_ptr<const dxp::spirv::Recipe>
#endif
   >;

// Recipe settings point at these strings. Keep each recipe in the deque, including when its file is removed.
struct Recipe
{
   struct Env
   {
      std::string name;
      std::string label;
      std::string tooltip;
      std::string key;
      Settings::Visibility visibility = Settings::Visibility::Development;
      dxp::PrimitiveValue default_value = false;
   };

   std::string identity;
   std::filesystem::path path;
   ShaderModel model = ShaderModel::Sm5;
   std::optional<ShaderStage> stage;
   std::string stage_name;
   std::string name;
   std::string description;
   std::string key;
   bool registered = false;
   Settings::Visibility visibility = Settings::Visibility::Development;
   bool default_enabled = true;
   Mode mode = Mode::Async;
   std::vector<Env> env;
   // The recipe's LUMA_SPACE, typed by its default: the host's value, not a setting (GetLumaSpace)
   std::optional<dxp::PrimitiveValue> luma_space;
   // Replaced by a reload under recipes_mutex.
   std::optional<ParsedRecipe> parsed;
   uint64_t content = 0; // FNV-1a of the file: a changed recipe misses the cache
   std::string error;
};

std::mutex recipes_mutex;
std::deque<Recipe> recipes;

// The index of what recipe chains did to shaders, by patch key. Lock order: never held with another lock.
std::mutex index_mutex;
std::unordered_map<std::string, IndexEntry> index;
bool index_loaded = false;
std::atomic<bool> index_dirty = false;
bool saving_index = false; // Presenting thread

// A parsed recipe and its environment as of the snapshot.
struct Link
{
   Mode mode = Mode::Async;
   std::string identity;
   ShaderModel model = ShaderModel::Sm5;
   std::optional<ShaderStage> stage;
   ParsedRecipe recipe;
   dxp::PatchOptions options;
   std::string key; // What the recipe and its environment are, for the cache key
};

using Chain = std::vector<Link>;
// Immutable snapshots shared by creation threads and workers. Invalidated under recipes_mutex.
std::map<Api, std::shared_ptr<const Chain>> chains;

// SM5 has none of the last two
constexpr std::pair<std::string_view, ShaderStage> STAGE_FOLDERS[] = {{"VS", ShaderStage::Vertex}, {"HS", ShaderStage::Hull}, {"DS", ShaderStage::Domain},
   {"GS", ShaderStage::Geometry}, {"PS", ShaderStage::Pixel}, {"CS", ShaderStage::Compute}, {"AS", ShaderStage::Amplification}, {"MS", ShaderStage::Mesh}};

std::optional<std::string> ReadFile(const std::filesystem::path& path)
{
   std::ifstream stream(path, std::ios::binary);
   if (!stream)
      return std::nullopt;
   return std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
}

Settings::Visibility ParseVisibility(const dxp::MetaValue* value, Settings::Visibility fallback)
{
   const std::string* text = value ? value->AsString() : nullptr;
   if (!text)
      return fallback;
   if (*text == "release")
      return Settings::Visibility::Release;
   if (*text == "test")
      return Settings::Visibility::Test;
   if (*text == "development")
      return Settings::Visibility::Development;
   Log::Warning("Shaders: unknown recipe visibility \"{}\" (release, test, development)", *text);
   return fallback;
}

std::string ToText(const dxp::PrimitiveValue& value)
{
   return std::visit(
      [](const auto& typed) -> std::string {
         if constexpr (std::is_same_v<std::decay_t<decltype(typed)>, bool>)
            return typed ? "true" : "false";
         else
            return std::format("{}", typed);
      },
      value);
}

Settings::Value ToSetting(const dxp::PrimitiveValue& value)
{
   return std::visit(
      [](const auto& typed) -> Settings::Value {
         using T = std::decay_t<decltype(typed)>;
         if constexpr (std::is_same_v<T, bool>)
            return typed;
         else if constexpr (std::is_same_v<T, double>)
            return float(typed);
         else
            return int32_t(typed);
      },
      value);
}

// The setting's value with the type of the recipe's default (DXP compares immediates by type)
dxp::PrimitiveValue FromSetting(const Settings::Value& value, const dxp::PrimitiveValue& type_of)
{
   double number = 0.0;
   if (const bool* typed = std::get_if<bool>(&value))
      number = *typed ? 1.0 : 0.0;
   else if (const int32_t* typed_int = std::get_if<int32_t>(&value))
      number = double(*typed_int);
   else if (const float* typed_float = std::get_if<float>(&value))
      number = double(*typed_float);
   return std::visit([number](const auto& typed) -> dxp::PrimitiveValue { return std::decay_t<decltype(typed)>(number); }, type_of);
}

// Parses the file into `recipe`, under recipes_mutex.
void Parse(Recipe& recipe)
{
   const std::optional<std::string> text = ReadFile(recipe.path);
   if (!text)
   {
      recipe.error = "The file is gone";
      recipe.parsed.reset();
      return;
   }
   // Before DXP runs: a crash inside it (it can't report one) then names the recipe
   Log::Info("Shaders: parsing {} recipe {}", GetModelName(recipe.model), recipe.identity);
   const auto parse = [&]<typename T>(std::type_identity<T>) {
      auto parsed = T::ParseFromText(*text, recipe.identity);
      // Executing it does this too, but then it fails on every shader and takes the other recipes' patches with it
      if (const auto valid = parsed ? ValidateRecipe(*parsed) : std::expected<void, std::string>(); !valid)
         parsed = std::unexpected(valid.error());
      if (parsed)
      {
         recipe.parsed = std::make_shared<const T>(std::move(*parsed));
         return true;
      }
      // Its shaders go back to the game's until it's fixed and reloaded
      recipe.error = parsed.error();
      recipe.parsed.reset();
      Log::Error("Shaders: {} recipe {} doesn't parse: {}", GetModelName(recipe.model), recipe.identity, recipe.error);
      return false;
   };
   bool parsed = false;
   switch (recipe.model)
   {
   case ShaderModel::Sm5: parsed = parse(std::type_identity<dxp::sm5::Recipe>{}); break;
   case ShaderModel::Sm6:
#ifdef _WIN64
      parsed = parse(std::type_identity<dxp::sm6::Recipe>{});
#endif
      break;
   case ShaderModel::Spirv:
#ifdef LUMA_HAS_SPIRV_RECIPES
      parsed = parse(std::type_identity<dxp::spirv::Recipe>{});
#endif
      break;
   }
   if (!parsed)
      return;
   recipe.error.clear();
   recipe.content = Utils::Hash::Name(*text);
   recipe.luma_space.reset();
   const auto& env_map = std::visit([](const auto& r) -> const std::unordered_map<std::string, dxp::PrimitiveValue>& { return r->GetEnv(); }, *recipe.parsed);
   if (const auto it = env_map.find(std::string(LUMA_SPACE)); it != env_map.end())
      recipe.luma_space = it->second;
}

// Whether `name`, a recipe's identity or that without its model ("Global/PS/example.recipe.yml"), is this one's
bool IsNamed(std::string_view name, std::string_view identity, ShaderModel model)
{
   if (name == identity)
      return true;
   const std::string folder = std::format("{}/", GetModelName(model));
   const size_t start = identity.find(folder);
   return start != std::string_view::npos && name.size() == identity.size() - folder.size() && name.starts_with(identity.substr(0, start)) &&
      name.substr(start) == identity.substr(start + folder.size());
}

// The recipe files under Recipes/SM5, Recipes/SM6 and Recipes/SPIRV, of the APIs the game has: each model root for any stage, its stage folders for one.
void Scan(std::deque<Recipe>& found, const std::filesystem::path& root, std::string_view prefix)
{
   const auto scan_folder = [&](const std::filesystem::path& folder, ShaderModel model, std::optional<ShaderStage> stage, std::string_view stage_name) {
      std::error_code error;
      std::vector<std::filesystem::path> files;
      for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error))
      {
         const std::wstring name = it->path().filename().wstring();
         if (it->is_regular_file(error) && name.ends_with(L".recipe.yml"))
            files.push_back(it->path());
      }
      std::ranges::sort(files, {}, [](const std::filesystem::path& path) { return path.filename().wstring(); });
      for (const std::filesystem::path& path : files)
      {
         std::string identity(prefix);
         identity += Utils::Strings::ToUtf8(std::filesystem::path(path.lexically_relative(root).generic_wstring()));
         if (!prefix.empty() && std::ranges::none_of(global_recipes, [&](const std::string& name) { return IsNamed(name, identity, model); }))
            continue;
         Recipe& recipe = found.emplace_back();
         recipe.identity = std::move(identity);
         recipe.path = path;
         recipe.model = model;
         recipe.stage = stage;
         recipe.stage_name = stage_name;
      }
   };
   const auto scan_model = [&](ShaderModel model, ApiSet apis, std::span<const std::pair<std::string_view, ShaderStage>> stages) {
      if (!Game::Registry::GetSupportedApis().Intersects(apis))
         return;
      const std::filesystem::path model_root = root / GetModelName(model);
      scan_folder(model_root, model, std::nullopt, {});
      for (const auto& [name, stage] : stages)
         scan_folder(model_root / name, model, stage, name);
      std::error_code error;
      for (std::filesystem::directory_iterator it(model_root, error), end; !error && it != end; it.increment(error))
      {
         const std::string name = Utils::Strings::ToUtf8(it->path().filename());
         if (it->is_directory(error) && !std::ranges::contains(stages, name, &std::pair<std::string_view, ShaderStage>::first))
            Log::Warning("Shaders: recipe folder {}/{} isn't a valid stage, it's ignored", GetModelName(model), name);
      }
   };
   scan_model(ShaderModel::Sm5, {Api::D3D11, Api::D3D12}, std::span(STAGE_FOLDERS).first<6>());
#ifdef _WIN64
   scan_model(ShaderModel::Sm6, {Api::D3D11, Api::D3D12}, STAGE_FOLDERS);
#endif
#ifdef LUMA_HAS_SPIRV_RECIPES
   scan_model(ShaderModel::Spirv, {Api::Vulkan}, STAGE_FOLDERS);
#endif
   // Global also holds engine-specific recipes loaded directly by their consumers.
   if (!prefix.empty())
      return;
   std::error_code error;
   for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
   {
      const std::string name = Utils::Strings::ToUtf8(it->path().filename());
      if (it->is_directory(error) && name != "SM5" && name != "SM6" && name != "SPIRV")
         Log::Warning("Shaders: recipe folder {} must live under Recipes/SM5, Recipes/SM6 or Recipes/SPIRV, it's ignored", name);
      else if (it->is_regular_file(error) && name.ends_with(".recipe.yml"))
         Log::Warning("Shaders: recipe {} must live under Recipes/SM5, Recipes/SM6 or Recipes/SPIRV, it's ignored", name);
   }
}

// The recipe's own description (its `meta:`), which DXP reports without reading: name, description, default_enabled, visibility,
// env: {VAR: {label, tooltip, visibility}}
void ReadMeta(Recipe& recipe)
{
   const std::optional<dxp::MetaValue> meta = recipe.parsed ? std::visit([](const auto& r) { return r->GetMeta(); }, *recipe.parsed) : std::nullopt;
   recipe.name = recipe.identity;
   if (!meta)
      return;
   if (const dxp::MetaValue* name = meta->Find("name"); name && name->AsString())
   {
      recipe.name = *name->AsString();
      recipe.registered = true;
      recipe.visibility = Settings::Visibility::Release;
   }
   if (const dxp::MetaValue* description = meta->Find("description"); description && description->AsString())
      recipe.description = *description->AsString();
   if (const dxp::MetaValue* enabled = meta->Find("default_enabled"); enabled && enabled->AsBool())
      recipe.default_enabled = *enabled->AsBool();
   recipe.visibility = ParseVisibility(meta->Find("visibility"), recipe.visibility);
}

void RegisterSettings(Recipe& recipe, std::vector<const Settings::Setting*>& added_settings)
{
   const auto add = [&](const Settings::Setting& setting) {
      if (Settings::Register(std::span(&setting, 1), Settings::Kind::Recipe))
         added_settings.push_back(Settings::Find(setting.key));
   };
   recipe.key = "Recipes." + recipe.identity;
   add({.key = recipe.key,
      .label = recipe.name,
      .tooltip = recipe.description,
      .section = Settings::Section::Recipes,
      .visibility = recipe.visibility,
      .default_value = recipe.default_enabled,
      .source = Settings::Sources::Recipe{recipe.identity, {}}});
   const std::optional<dxp::MetaValue> meta = std::visit([](const auto& r) { return r->GetMeta(); }, *recipe.parsed);
   const dxp::MetaValue* env_meta = meta ? meta->Find("env") : nullptr;
   const auto& env_map = std::visit([](const auto& r) -> const std::unordered_map<std::string, dxp::PrimitiveValue>& { return r->GetEnv(); }, *recipe.parsed);
   std::vector<std::pair<std::string, dxp::PrimitiveValue>> env(env_map.begin(), env_map.end());
   std::ranges::sort(env, {}, &std::pair<std::string, dxp::PrimitiveValue>::first);
   for (auto& [name, value] : env)
   {
      if (name == LUMA_SPACE)
         continue;
      Recipe::Env& variable = recipe.env.emplace_back();
      variable.name = name;
      variable.label = name;
      variable.default_value = value;
      variable.key = std::format("Recipes.{}.{}", recipe.identity, name);
      // An environment value the recipe doesn't describe is a developer's knob
      if (const dxp::MetaValue* described = env_meta ? env_meta->Find(name) : nullptr)
      {
         if (const dxp::MetaValue* label = described->Find("label"); label && label->AsString())
            variable.label = *label->AsString();
         if (const dxp::MetaValue* tooltip = described->Find("tooltip"); tooltip && tooltip->AsString())
            variable.tooltip = *tooltip->AsString();
         variable.visibility = ParseVisibility(described->Find("visibility"), recipe.visibility);
      }
   }
   for (const Recipe::Env& variable : recipe.env)
   {
      add({.key = variable.key,
         .label = variable.label,
         .tooltip = variable.tooltip,
         .section = Settings::Section::Recipes,
         .visibility = variable.visibility,
         .default_value = ToSetting(variable.default_value),
         .source = Settings::Sources::Recipe{recipe.identity, variable.name}});
   }
}

std::vector<const Settings::Setting*> ReadRecipes()
{
   std::deque<Recipe> scanned;
   if (!global_recipes.empty())
      Scan(scanned, System::Paths::GetGlobalRecipes(), "Global/");
   Scan(scanned, System::Paths::GetRecipes(), {});
   std::vector<const Settings::Setting*> added_settings;
   std::scoped_lock lock(recipes_mutex);
   chains.clear();
   for (Recipe& recipe : recipes)
   {
      recipe.parsed.reset();
      recipe.error = "The file is gone";
   }
   for (Recipe& file : scanned)
   {
      const auto known = std::ranges::find(recipes, file.identity, &Recipe::identity);
      Recipe& recipe = known == recipes.end() ? recipes.emplace_back(std::move(file)) : *known;
      Parse(recipe);
      if (recipe.key.empty())
      {
         ReadMeta(recipe);
         for (const auto& [name, set] : recipe_options)
         {
            if (!IsNamed(name, recipe.identity, recipe.model))
               continue;
            recipe.default_enabled = set.default_enabled.value_or(recipe.default_enabled);
            if (set.mode == Mode::Sync)
               recipe.mode = Mode::Sync;
         }
         if (recipe.parsed)
            RegisterSettings(recipe, added_settings);
      }
   }
   return added_settings;
}

std::shared_ptr<const Chain> MakeChain(Api api)
{
   std::scoped_lock lock(recipes_mutex);
   auto& snapshot = chains[api];
   if (snapshot)
      return snapshot;
   Chain chain;
   for (const Recipe& recipe : recipes)
   {
      if (!recipe.parsed || !Settings::Get<bool>(recipe.key))
         continue;
      Link& link = chain.emplace_back();
      link.mode = recipe.mode;
      link.identity = recipe.identity;
      link.model = recipe.model;
      link.stage = recipe.stage;
      link.recipe = *recipe.parsed;
      link.key = std::format("{}#{:016X}", recipe.identity, recipe.content);
      for (const Recipe::Env& variable : recipe.env)
      {
         const dxp::PrimitiveValue value = FromSetting(Settings::GetValue(variable.key).value_or(ToSetting(variable.default_value)), variable.default_value);
         link.options.SetEnv(variable.name, value);
         link.key += std::format(";{}={}", variable.name, ToText(value));
      }
      // D3D12's shader becomes SM5.1 to name it (`upgrade_to_sm51: auto`). In the key, so D3D11 and D3D12 never share a cache entry.
      if (recipe.luma_space)
      {
         const dxp::PrimitiveValue value = FromSetting(Settings::Value(int32_t(GetLumaSpace(api))), *recipe.luma_space);
         link.options.SetEnv(std::string(LUMA_SPACE), value);
         link.key += std::format(";{}={}", LUMA_SPACE, ToText(value));
      }
   }
   // Keep the same order after reloads. Global first, then game. Within each root, model-wide before stage-specific.
   std::ranges::sort(chain, {}, [](const Link& link) {
      return std::tuple(!link.identity.starts_with("Global/"), link.stage.has_value(), std::string_view(link.identity));
   });
   snapshot = std::make_shared<const Chain>(std::move(chain));
   return snapshot;
}

std::string_view GetKindName(dxp::BindingClass kind)
{
   switch (kind)
   {
   case dxp::BindingClass::Texture: return "texture";
   case dxp::BindingClass::TextureUav: return "texture uav";
   case dxp::BindingClass::RawResource: return "raw buffer";
   case dxp::BindingClass::StructuredResource: return "structured buffer";
   case dxp::BindingClass::CBuffer: return "cbuffer";
   case dxp::BindingClass::Sampler: return "sampler";
   case dxp::BindingClass::Uav: return "uav";
   case dxp::BindingClass::Temp: return "temp";
   case dxp::BindingClass::Input: return "input";
   case dxp::BindingClass::Output: return "output";
   default: return "other";
   }
}

void LoadIndex()
{
   std::scoped_lock lock(index_mutex);
   if (index_loaded)
      return;
   index_loaded = true;
   if (const std::optional<std::string> text = Cache::ReadPatchIndex())
   {
      if (auto parsed = Utils::Json::Read<decltype(index)>(*text))
         index = std::move(*parsed);
      else
      {
         Log::Warning("Shaders: the patch index in the cache doesn't read, patching again");
         index.clear();
      }
   }
}

void SaveIndex()
{
   std::string text;
   {
      std::scoped_lock lock(index_mutex);
      if (!index_dirty)
         return;
      index_dirty = false;
      text = Utils::Json::Write(index);
   }
   Cache::WritePatchIndex(text);
}

// What the recipe chain makes of one shader: from the index and the cache, or by running it (and writing both)
struct ChainResult
{
   std::vector<uint8_t> bytecode; // Empty when no recipe changed it
   IndexEntry entry;
   bool has_async = false;
   bool ran = false; // A recipe applies to the shader's stage
   bool cached = false;
   std::string error;
   std::string report;
};

// An older DXP doesn't tell them
template <typename Report>
void AddRequirements(const Report& report, IndexEntry& entry)
{
   if constexpr (requires { report.added_capabilities; })
   {
      entry.capabilities.append_range(report.added_capabilities);
      entry.extensions.append_range(report.added_extensions);
   }
}

ChainResult RunChain(const Database::Shader& shader, std::span<const uint8_t> game_code, const Chain& chain, ShaderModel model, bool sync)
{
   ChainResult result;
   std::string chain_key = std::format("dxp {}", DXP_VERSION_STRING);
   std::vector<const Link*> links;
   for (const Link& link : chain)
   {
      if (link.model != model || (link.stage && !shader.stages.Has(*link.stage)))
         continue;
      if (sync && link.mode == Mode::Async)
      {
         result.has_async = true;
         continue;
      }
      links.push_back(&link);
      chain_key += "|" + link.key;
   }
   if (links.empty())
      return result;
   result.ran = true;
   LoadIndex();
   const uint64_t key = Cache::GetPatchKey(shader.hash, chain_key);
   const std::string key_text = std::format("{:016X}", key);
   {
      std::scoped_lock lock(index_mutex);
      if (const auto it = index.find(key_text); it != index.end())
      {
         result.entry = it->second;
         result.cached = true;
      }
   }
   if (result.cached)
   {
      if (!result.entry.modified)
         return result;
      if (std::optional<Bytecode> bytecode = Cache::ReadShader(key))
      {
         result.bytecode = std::move(*bytecode);
         return result;
      }
      // The index outlived its bytecode (a cleared folder): patched again
      result.cached = false;
      result.entry = {};
   }

   // Each enabled recipe patches the previous one's output
   std::vector<uint8_t> code;
   std::map<std::string, dxp::ResourceBinding> bindings;
   for (const Link* link : links)
   {
      dxp::PatchOptions link_options = link->options;
      link_options.logger = [identity = link->identity, hash = shader.hash](dxp::LogLevel level, const std::string& message) {
         if (level == dxp::LogLevel::Error)
            Log::Error("Shaders: recipe {} on 0x{:08X}: {}", identity, hash, message);
         else if (level == dxp::LogLevel::Warning)
            Log::Warning("Shaders: recipe {} on 0x{:08X}: {}", identity, hash, message);
      };
      const std::span<const uint8_t> input = code.empty() ? game_code : std::span<const uint8_t>(code);
      std::expected<dxp::RecipeReport, std::string> report;
      try
      {
         report = std::visit([&](const auto& recipe) { return recipe->Execute(input, link_options); }, link->recipe);
      }
      catch (const std::exception& exception)
      {
         report = std::unexpected(std::string(exception.what()));
      }
      if (!report)
      {
         // Not cached: a failure may be the recipe's, fixed by editing it, which changes its key anyway
         result.error += std::format("{}: {}\n", link->identity, report.error());
         continue;
      }
#if DEVELOPMENT
      for (const dxp::StepReport& step : report->steps)
      {
         if (const dxp::ApplyRuleResults* rule = std::get_if<dxp::ApplyRuleResults>(&step.results))
            result.report += std::format("{} {}: {} matched, {} applied\n", link->identity, step.name, rule->match_count, rule->applied_count);
         else
            result.report += std::format("{} {}: {}\n", link->identity, step.name, step.success ? "done" : "skipped");
      }
#endif
      if (!report->modified || report->output_bytes.empty())
         continue;
      code = std::move(report->output_bytes);
      result.entry.recipes.push_back(link->identity);
      for (auto& [handle, binding] : report->new_bindings)
         bindings.insert_or_assign(handle, binding);
      AddRequirements(*report, result.entry);
   }
   if (!result.error.empty())
      return result;
   if (model == ShaderModel::Sm6 && !code.empty() && !Compiler::IsSignedDxil(code))
   {
      if (std::expected<Bytecode, std::string> signed_dxil = Compiler::SignDxil(code))
         code = std::move(*signed_dxil);
      else
      {
         result.error += std::format("DXIL signing failed: {}\n", signed_dxil.error());
         return result;
      }
   }
   result.entry.modified = !code.empty();
   for (const auto& [handle, binding] : bindings)
      result.entry.bindings.push_back({handle, std::string(GetKindName(binding.binding_class)), binding.register_index, binding.space});
   if (result.entry.modified)
   {
      Cache::WriteShader(key, code);
      result.bytecode = std::move(code);
   }
   std::scoped_lock lock(index_mutex);
   index.insert_or_assign(key_text, result.entry);
   index_dirty = true;
   return result;
}
#endif

struct Outcome
{
   PatchInfo info;
   bool has_async = false;
   bool considered = false; // A callback or a recipe applied: it has an entry in the dev tools
   std::shared_ptr<const CompiledShader> compiled; // Null when it isn't patched (or can't be used)
};

struct Job
{
   std::weak_ptr<Store> store;
   Api api = Api::D3D11;
   Hooks::Vulkan::ShaderSupport support; // Of a Vulkan device
   std::vector<const Database::Shader*> shaders;
   bool all = false;
   bool sync = false;
#if LUMA_USE_DXP
   std::shared_ptr<const Chain> chain;
#endif
   std::vector<Outcome> outcomes;
};

// D3D12 and Vulkan bind Luma's cbuffers at their slots and its textures and samplers through its table or set, all in its space: a binding
// elsewhere can't be read. An empty string when it's where the API has it.
std::string CheckRegister(Api api, const BindingInfo& binding, std::optional<uint32_t> entry)
{
   const uint32_t space = GetLumaSpace(api);
   const std::string_view api_name = api == Api::Vulkan ? "Vulkan" : "D3D12";
   if (binding.kind == "cbuffer")
   {
      const std::optional<uint32_t> root_index = entry ? Resources::LumaCBuffers::GetRootIndex(*entry) : std::nullopt;
      const Resources::LumaCBuffers::Options& cbuffers = Resources::LumaCBuffers::GetOptions();
      const uint32_t slot = root_index == 0 ? cbuffers.settings_slot : cbuffers.data_slot;
      if (root_index && binding.slot == slot && binding.space == space)
         return {};
      return std::format("cbuffer \"{}\" is at b{} space{}, {} binds it at b{} space{} (the recipe's LUMA_SPACE)\n", binding.handle, binding.slot, binding.space,
         api_name, slot, space);
   }
   static_assert(Resources::Bindings::VULKAN_FIRST_TEXTURE == Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER);
   static_assert(Resources::Bindings::VULKAN_TEXTURES == Resources::Bindings::D3D12_TEXTURE_REGISTERS);
   const bool sampler = binding.kind == "sampler";
   const uint32_t first = sampler ? Resources::Bindings::VULKAN_FIRST_SAMPLER : Resources::Bindings::D3D12_FIRST_TEXTURE_REGISTER;
   const uint32_t last = first + (sampler ? Resources::Bindings::D3D12_STATIC_SAMPLERS : Resources::Bindings::D3D12_TEXTURE_REGISTERS) - 1;
   if (binding.space == space && binding.slot >= first && binding.slot <= last)
      return {};
   const char type = sampler ? 's' : 't';
   return std::format("{} \"{}\" is at {}{} space{}, {} has Luma's at {}{} to {}{} space{} (the recipe's LUMA_SPACE{})\n", binding.kind, binding.handle, type, binding.slot,
      binding.space, api_name, type, first, type, last, space, api == Api::D3D12 ? " and `reverse_bind`" : "");
}

// Temps and signature inputs/outputs a recipe adds live in the shader: nothing for Luma to bind. ("other" is how older cache
// entries named them.)
bool IsInShader(std::string_view kind)
{
   return kind == "temp" || kind == "input" || kind == "output" || kind == "other";
}

// The requests of a patch's bindings, by Resources::Database name. False, with `info.error`, when one can't be had.
bool ResolveBindings(PatchInfo& info, std::vector<Request>& requests, Api api)
{
   bool usable = true;
   for (BindingInfo& binding : info.bindings)
   {
      if (IsInShader(binding.kind))
      {
         binding.resolved = true;
         continue;
      }
      // Luma's static samplers have no entry, they are known by their binding
      if (api == Api::Vulkan && binding.kind == "sampler")
      {
         const std::string error = CheckRegister(api, binding, {});
         binding.resolved = error.empty();
         usable &= binding.resolved;
         info.error += error;
         continue;
      }
      const std::optional<uint32_t> entry = Resources::Database::Find(Utils::Hash::Name(binding.handle));
      const auto kind_matches = [&](Resources::Database::Kind kind) {
         return (binding.kind == "cbuffer" && kind == Resources::Database::Kind::ConstantBuffer) ||
            (binding.kind == "texture" && Resources::Database::IsTexture(kind));
      };
      binding.resolved = entry && kind_matches(Resources::Database::Get(*entry).kind);
      if (!binding.resolved)
      {
         info.error += std::format("No {} named \"{}\" in Luma's resources (register {})\n", binding.kind, binding.handle, binding.slot);
         usable = false;
         continue;
      }
      if (api != Api::D3D11)
      {
         if (const std::string error = CheckRegister(api, binding, entry); !error.empty())
         {
            info.error += error;
            usable = false;
            continue;
         }
      }
      requests.push_back({*entry, binding.slot});
   }
   return usable;
}

// Creation thread for the immediate subset, worker for the full ordered chain.
Outcome Patch(const Database::Shader& shader, const Job& job)
{
   Outcome outcome;
   PatchInfo& info = outcome.info;
   info.hash = shader.hash;
   info.stage = shader.stage;
   const StoredCode::View view = shader.bytecode.Read();
   const std::span<const uint8_t> game_code = view;
   if (game_code.empty())
      return outcome;
   // The game's patches win over recipes. The sync one runs here too when everything is patched again (a load).
   std::vector<uint8_t> bytecode;
   std::vector<std::string> capabilities;
   std::vector<std::string> extensions;
   if (options.patch_sync)
      bytecode = RunCallback(options.patch_sync, shader, game_code);
   if (bytecode.empty() && !job.sync && options.patch_async)
      bytecode = RunCallback(options.patch_async, shader, game_code);
   info.callback = !bytecode.empty();
   outcome.considered = info.callback;
#if LUMA_USE_DXP
   if (bytecode.empty() && job.chain && !job.chain->empty())
   {
      ShaderModel model = ShaderModel::Spirv;
      if (!Spirv::IsSpirv(game_code))
      {
         const std::optional<Container::Program> program = Container::GetProgram(game_code);
         model = program && program->dxil ? ShaderModel::Sm6 : ShaderModel::Sm5;
      }
      ChainResult result = RunChain(shader, game_code, *job.chain, model, job.sync);
      outcome.has_async = result.has_async;
      outcome.considered = result.ran;
      info.cached = result.cached;
      info.recipes = std::move(result.entry.recipes);
      info.error = std::move(result.error);
      info.report = std::move(result.report);
      for (IndexBinding& binding : result.entry.bindings)
         info.bindings.push_back({std::move(binding.handle), std::move(binding.kind), binding.slot, binding.space});
      bytecode = std::move(result.bytecode);
      capabilities = std::move(result.entry.capabilities);
      extensions = std::move(result.entry.extensions);
   }
#endif
   if (bytecode.empty())
      return outcome;
   std::vector<Request> requests;
   if (!info.error.empty() || !ResolveBindings(info, requests, job.api))
      return outcome;
   auto compiled = std::make_shared<CompiledShader>();
   if (job.api == Api::Vulkan)
   {
      const std::optional<Spirv::Module> module = Spirv::Reflect(bytecode);
      const std::optional<Spirv::Module> original = Spirv::Reflect(game_code);
      if (!module || !original)
      {
         info.error = "The patch isn't SPIR-V";
         return outcome;
      }
      info.error = Variants::Vulkan::CheckPatch(job.support, {.original = game_code, .patched = bytecode, .capabilities = capabilities, .extensions = extensions});
      if (!info.error.empty())
         return outcome;
      AddRequests(*compiled, *module, &*original);
      requests = std::move(compiled->requests);
   }
#if DEVELOPMENT || TEST
   if (!info.cached)
      Dump(shader, bytecode);
#endif
   compiled->bytecode = std::move(bytecode);
   compiled->requests = std::move(requests);
   compiled->is_patch = true;
   outcome.compiled = std::move(compiled);
   return outcome;
}

// Creation or presenting thread. No patching lock spans Variants::Update.
System::Jobs::Outcome Publish(Store& store, Job& job)
{
   State& state = store.patching;
   std::vector<Variants::Variant> changed;
   std::vector<uint32_t> removed;
   uint32_t patched = 0;
   uint32_t cached = 0;
   uint32_t failed = 0;
#if DEVELOPMENT || TEST
   for (Outcome& outcome : job.outcomes)
   {
      if (!outcome.compiled)
         continue;
      if (std::string errors = Invariants::CheckVariant(store.api, outcome.info.hash, outcome.info.callback ? "the game's bytecode patch" : "a recipe's patch", *outcome.compiled);
         !errors.empty())
      {
         outcome.compiled.reset();
         outcome.info.error = std::move(errors);
      }
   }
#endif
   {
      std::scoped_lock lock(state.patches_mutex);
      for (Outcome& outcome : job.outcomes)
      {
         const uint32_t hash = outcome.info.hash;
         if (state.sync_patched.contains(hash))
            continue;
         if (job.sync && outcome.info.callback && loaded)
            state.sync_patched.insert(hash);
         outcome.info.patched = outcome.compiled && loaded;
         if (outcome.info.patched)
         {
            std::string file = outcome.info.callback ? "the game's bytecode patch" : "";
            for (const std::string& recipe : outcome.info.recipes)
               file += (file.empty() ? "" : ", ") + recipe;
            changed.push_back({.hash = hash, .source = Variants::Source::Patch, .priority = Variants::PATCH_PRIORITY, .file = std::move(file), .compiled = std::move(outcome.compiled)});
            patched++;
            cached += outcome.info.cached;
         }
         else
         {
            removed.push_back(hash);
            failed += !outcome.info.error.empty();
         }
         if (outcome.considered)
            state.patches.insert_or_assign(hash, std::move(outcome.info));
         else
            state.patches.erase(hash);
      }
   }
   Variants::Update(store, Variants::Source::Patch, std::move(changed), removed);
   state.generation.fetch_add(1, std::memory_order_release);
   if (job.sync)
      return {};
   state.running = false;
   if (failed)
      return {true, std::format("{} shader patch{} failed, see the Patches tab", failed, failed == 1 ? "" : "es")};
   // A job for shaders the game just created has nothing to say: only a job patching everything again reports
   if (!job.all)
      return {};
   return {false, std::format("Patches ready: {} shader{} patched, {} from the cache", patched, patched == 1 ? "" : "s", cached)};
}

void PatchAllAgain()
{
   for (const std::shared_ptr<Store>& store : GetStores())
   {
      std::scoped_lock lock(store->patching.shaders_mutex);
      ++store->patching.revision;
      store->patching.patch_all = true;
   }
}

void OnSettingChanged(const Settings::Setting& setting, const Settings::Value&)
{
   if (std::holds_alternative<Settings::Sources::Recipe>(setting.source))
   {
#if LUMA_USE_DXP
      {
         std::scoped_lock lock(recipes_mutex);
         chains.clear();
      }
#endif
      PatchAllAgain();
   }
}

// Presenting thread
void QueueJob(const std::shared_ptr<Store>& store)
{
   State& state = store->patching;
   if (state.running)
      return;
   auto job = std::make_shared<Job>();
   job->store = store;
   job->api = store->api;
   job->support = state.support;
   {
      std::scoped_lock lock(state.shaders_mutex);
      if (!state.patch_all && state.pending.empty())
         return;
      state.running = true;
      job->all = state.patch_all.exchange(false, std::memory_order_acq_rel);
      if (job->all)
      {
         state.pending.clear();
         job->shaders = state.created;
      }
      else
         job->shaders.swap(state.pending);
   }
   if (job->shaders.empty())
   {
      state.generation.fetch_add(1, std::memory_order_release);
      state.running = false;
      return;
   }
#if LUMA_USE_DXP
   job->chain = MakeChain(store->api);
#endif
   System::Jobs::Queue(
      "Patching shaders",
      [job] {
         const uint32_t total = uint32_t(job->shaders.size());
         System::Jobs::SetProgress(0, total);
         job->outcomes.reserve(total);
         for (const Database::Shader* shader : job->shaders)
         {
            if (job->store.expired())
               break;
            job->outcomes.push_back(Patch(*shader, *job));
            System::Jobs::SetProgress(uint32_t(job->outcomes.size()), total);
         }
      },
      [job] {
         const std::shared_ptr<Store> store = job->store.lock();
         return store ? Publish(*store, *job) : System::Jobs::Outcome{};
      });
}
} // namespace

void SetOptions(const Options& set)
{
   options = set;
}

const Options& GetOptions()
{
   return options;
}

void UseGlobalRecipe(std::string_view identity)
{
   if (!identity.starts_with("Global/"))
   {
      Log::Warning("Shaders: global recipe identity {} must start with Global/", identity);
      return;
   }
   global_recipes.emplace(identity);
}

void SetRecipeDefaultEnabled(std::string_view identity, bool enabled)
{
   recipe_options[std::string(identity)].default_enabled = enabled;
}

void SetRecipeMode(std::string_view identity, Mode mode)
{
   recipe_options[std::string(identity)].mode = mode;
}

void Register()
{
#if LUMA_USE_DXP
   has_sync_recipes = std::ranges::any_of(recipe_options, [](const auto& item) { return item.second.mode == Mode::Sync; });
   ReadRecipes();
   if (!recipes.empty())
      Log::Info("Shaders: found {} recipe{}", recipes.size(), recipes.size() == 1 ? "" : "s");
   // A recipe can be added after startup. Keep original bytecode and pipeline descriptions even with an empty Recipes folder.
   needed = true;
#ifdef LUMA_HAS_SPIRV_RECIPES
#if DEVELOPMENT
   has_spirv_recipes = Game::Registry::GetSupportedApis().Has(Api::Vulkan);
#else
   has_spirv_recipes = std::ranges::contains(recipes, ShaderModel::Spirv, &Recipe::model);
#endif
#endif
#else
   std::error_code error;
   if (std::filesystem::exists(System::Paths::GetRecipes(), error) && !std::filesystem::is_empty(System::Paths::GetRecipes(), error))
      Log::Warning("Shaders: this build has no DXP (UseLumaDXP), the recipes are ignored");
#endif
   needed |= options.patch_sync || options.patch_async;
   if (needed)
      Settings::AddChangeListener(&OnSettingChanged);
}

bool PatchesSpirv()
{
   return options.patch_sync || options.patch_async || has_spirv_recipes;
}

bool IsSupported()
{
   if (PatchesSpirv() && Game::Registry::HasSupportedApi({Api::Vulkan}))
      return true;
   const bool supported = Game::Registry::HasSupportedApi({Api::D3D11, Api::D3D12});
#if LUMA_USE_DXP
   return supported;
#else
   return supported && IsNeeded();
#endif
}

bool IsNeeded()
{
   return needed;
}

void TrackShader(Store& store, const Database::Shader& shader)
{
   if (!needed || shader.bytecode.IsEmpty())
      return;
   State& state = store.patching;
   std::unique_lock lock(state.shaders_mutex);
   const auto [it, inserted] = state.creators.try_emplace(shader.hash);
   // References survive a rehash while the lock is released. Don't wait on a reentrant call from the callback.
   std::thread::id& creator = it->second;
   if (!inserted)
   {
      if (creator != std::this_thread::get_id())
         state.published.wait(lock, [&] { return creator == std::thread::id{}; });
      return;
   }
   if (!loaded || (!options.patch_sync && !has_sync_recipes))
   {
      state.created.push_back(&shader);
      state.pending.push_back(&shader);
      return;
   }
   creator = std::this_thread::get_id();
   const uint64_t revision = state.revision;
   lock.unlock();

   Job job;
   job.api = store.api;
   job.support = state.support;
   job.sync = true;
#if LUMA_USE_DXP
   if (has_sync_recipes)
      job.chain = MakeChain(store.api);
#endif
   Outcome outcome = Patch(shader, job);
   // Only the game's callback permanently wins. A mixed chain starts again from the original on the worker, which has nothing to do for the
   // others: recipes added or switched on later patch everything again.
   bool has_async = options.patch_async || outcome.has_async;
#if LUMA_USE_DXP
   has_async |= !has_sync_recipes && !MakeChain(store.api)->empty();
#endif
   const bool pending = !outcome.info.callback && has_async;
   if (outcome.considered)
   {
      job.outcomes.push_back(std::move(outcome));
      Publish(store, job);
      // An unload may have removed this hash between recording it and publishing the variant.
      if (!loaded)
         Variants::Update(store, Variants::Source::Patch, {}, std::span(&shader.hash, 1));
   }

   // A full job must never race the immediate publication for this hash. Catch up if it already took its snapshot.
   lock.lock();
   state.created.push_back(&shader);
   if (pending || revision != state.revision)
      state.pending.push_back(&shader);
   creator = {};
   lock.unlock();
   state.published.notify_all();
}

void PublishCompleted()
{
#if LUMA_USE_DXP
   // One writer across devices, including frames with only creation-time patches.
   if (index_dirty && !saving_index)
   {
      saving_index = true;
      System::Jobs::Queue("Saving patch index", SaveIndex, [] {
         saving_index = false;
         return System::Jobs::Outcome{};
      });
   }
#endif
   if (!needed || !loaded)
      return;
   for (const std::shared_ptr<Store>& store : GetStores())
      QueueJob(store);
}

void Reload()
{
#if LUMA_USE_DXP
   for (const Settings::Setting* setting : ReadRecipes())
      Settings::Storage::ApplySaved(*setting);
   {
      std::scoped_lock lock(recipes_mutex);
      chains.clear();
   }
#endif
   PatchAllAgain();
   Log::Info("Shaders: reloading the patches");
}

void SetLoaded(bool value)
{
   if (loaded.exchange(value) == value)
      return;
   if (value)
   {
      PatchAllAgain();
      Log::Info("Shaders: patches loaded");
      return;
   }
   for (const std::shared_ptr<Store>& store : GetStores())
   {
      State& state = store->patching;
      std::vector<uint32_t> removed;
      {
         std::scoped_lock lock(state.patches_mutex);
         for (auto& [hash, info] : state.patches)
         {
            removed.push_back(hash);
            info.patched = false;
         }
         state.sync_patched.clear();
      }
      Variants::Update(*store, Variants::Source::Patch, {}, removed);
      state.generation.fetch_add(1, std::memory_order_release);
   }
   Log::Info("Shaders: patches unloaded");
}

bool IsLoaded()
{
   return loaded.load(std::memory_order_acquire);
}

Status GetStatus(const Store* store)
{
   Status status = {.needed = needed, .loaded = loaded};
#if LUMA_USE_DXP
   {
      std::scoped_lock lock(recipes_mutex);
      status.recipes = uint32_t(recipes.size());
      status.broken_recipes = uint32_t(std::ranges::count_if(recipes, [](const Recipe& recipe) { return !recipe.error.empty(); }));
   }
#endif
   if (!store)
      return status;
   const State& state = store->patching;
   status.running = (status.loaded && state.patch_all) || state.running;
   status.generation = state.generation.load(std::memory_order_acquire);
   {
      std::scoped_lock lock(state.shaders_mutex);
      status.pending = uint32_t(state.pending.size());
   }
   std::scoped_lock lock(state.patches_mutex);
   status.shaders = uint32_t(state.patches.size());
   for (const auto& [hash, info] : state.patches)
   {
      if (info.patched)
         status.patched++;
      else if (!info.error.empty())
         status.failed++;
      else
         status.unmatched++;
   }
   return status;
}

std::vector<RecipeInfo> GetRecipes([[maybe_unused]] const Store* store)
{
   std::vector<RecipeInfo> list;
#if LUMA_USE_DXP
   {
      std::scoped_lock lock(recipes_mutex);
      for (const Recipe& recipe : recipes)
      {
         RecipeInfo& info = list.emplace_back();
         info.identity = recipe.identity;
         info.path = recipe.path;
         info.name = recipe.name;
         info.description = recipe.description;
         info.shader_model = GetModelName(recipe.model);
         info.stage = recipe.stage_name;
         info.key = recipe.key;
         info.mode = recipe.mode;
         info.enabled = Settings::Get<bool>(recipe.key);
         info.registered = recipe.registered;
         info.error = recipe.error;
         for (const Recipe::Env& variable : recipe.env)
         {
            const std::optional<Settings::Value> value = Settings::GetValue(variable.key);
            info.env.push_back({variable.name, variable.label, variable.key, ToText(variable.default_value),
               value ? ToText(FromSetting(*value, variable.default_value)) : ToText(variable.default_value)});
         }
      }
   }
   if (!store)
      return list;
   std::scoped_lock lock(store->patching.patches_mutex);
   for (const auto& [hash, patch] : store->patching.patches)
   {
      for (const std::string& identity : patch.recipes)
      {
         if (const auto it = std::ranges::find(list, identity, &RecipeInfo::identity); it != list.end() && patch.patched)
            it->matched++;
      }
   }
#endif
   return list;
}

std::vector<PatchInfo> GetPatches(const Store& store)
{
   std::scoped_lock lock(store.patching.patches_mutex);
   std::vector<PatchInfo> list;
   list.reserve(store.patching.patches.size());
   for (const auto& [hash, info] : store.patching.patches)
      list.push_back(info);
   return list;
}

std::optional<PatchInfo> FindPatch(const Store& store, uint32_t hash)
{
   std::scoped_lock lock(store.patching.patches_mutex);
   const auto it = store.patching.patches.find(hash);
   return it != store.patching.patches.end() ? std::optional(it->second) : std::nullopt;
}
} // namespace Patching
} // namespace Shaders
} // namespace Luma
