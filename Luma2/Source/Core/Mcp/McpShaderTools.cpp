#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <bitset>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "Shaders/ShaderDecompiler.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "Shaders/ShaderVariants.hpp"
#include "Shaders/Vulkan/VulkanPurple.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "System/JobQueue.hpp"
#include "System/Paths.hpp"
#include "Trace/Stats.hpp"
#include "Utils/Json.hpp"
#include "Utils/Strings.hpp"

namespace Luma {
namespace Mcp {
// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
struct Stats
{
   bool ok = true;
   std::string path;
   std::string note;
};

struct Shader
{
   std::string hash;
   std::optional<std::string> name;
   std::optional<std::string> dxvk_key; // What a replacement file is named by, if DXVK translated it
   std::string stage;
   std::optional<bool> live; // False for a shader without objects now (include_unloaded)
   uint32_t pipelines = 0; // The game's objects with this bytecode (a D3D11 pipeline is one shader)
   std::string replaced; // "file" or "none"
   std::string version;
   uint32_t bytes = 0;
   // From reflection, when it found them
   std::optional<std::vector<uint32_t>> cbs;
   std::optional<std::vector<uint32_t>> srvs;
   std::optional<std::vector<uint32_t>> uavs;
   std::optional<std::vector<uint32_t>> rtvs;
   std::optional<std::vector<uint32_t>> samplers;
};

struct ShaderList
{
   bool ok = true;
   std::vector<Shader> shaders;
   uint32_t live = 0;
   uint32_t loaded = 0;
   uint32_t matched = 0;
   uint32_t offset = 0;
   uint32_t returned = 0;
   std::vector<std::string> ignored_args;
};

struct ReplacementFile
{
   std::string file;
   bool is_hlsl = true;
   bool is_luma_native = false;
   bool compilation_failed = false;
   std::string compilation_errors;
   std::optional<std::string> binding_error; // Named by DXVK's key: why it can't run in place of this SPIR-V
   std::optional<std::string> disasm;
};

struct Replaced
{
   std::string hash;
   std::string stage;
   std::string replaced;
   std::string file;
};

struct ShaderStates
{
   bool ok = true;
   std::optional<std::string> api;
   std::string compilation_errors;
   bool loaded = true;
   std::vector<Replaced> replaced;
   std::vector<std::string> ignored_args;
};

struct ShaderState
{
   bool ok = true;
   std::optional<std::string> api;
   std::string hash;
   std::optional<std::string> name;
   std::optional<std::string> stage; // Unset if the game never created it
   std::optional<std::string> dxvk_key; // Unset if DXVK didn't translate it
   std::optional<std::string> dxvk_constants; // D3D9's float constants that a replacement and the module can read
   std::optional<std::string> dxvk_constants_error; // Why it has some that they can't
   uint32_t pipelines = 0;
   std::string replaced;
   // Its variants that compiled, highest priority first, and the trace's choice ("auto" when none: the highest-priority one runs)
   std::vector<std::string> variants;
   std::string forced = "auto";
   std::string action = "normal"; // Or "skip", "purple"
   std::optional<std::string> action_error; // Why it doesn't run purple
   std::optional<bool> applied; // Whether the draws take the new choice or action: not yet when the game is paused
   std::optional<ReplacementFile> custom_shader;
   std::vector<std::string> ignored_args;
};

struct DumpShader
{
   bool ok = true;
   std::string file;
   std::optional<std::string> dxvk_key;
   // With `decompile`
   std::optional<std::string> decompiled;
   std::optional<std::string> decompiler;
   std::optional<std::string> decompile_error;
   std::vector<std::string> ignored_args;
};

struct ReloadShaders
{
   bool ok = true;
   bool loaded = true;
   uint32_t replaced = 0; // Game shaders running a replacement now
   std::string compilation_errors;
   std::vector<std::string> ignored_args;
};
} // namespace Replies

namespace {
std::optional<std::string> GetName(const Shaders::Database::Shader& shader)
{
   std::string name = Shaders::Database::GetDisplayName(shader.hash);
   return name.empty() ? std::nullopt : std::optional(std::move(name));
}

// Replaced while the variants are loaded
bool IsReplaced(uint32_t hash)
{
   const std::shared_ptr<Shaders::Store> store = Shaders::GetShownStore();
   return Shaders::Variants::IsLoaded() && store && Shaders::Variants::HasVariant(*store, hash);
}

template <size_t N>
std::vector<uint32_t> ToList(const std::bitset<N>& slots)
{
   std::vector<uint32_t> list;
   for (uint32_t i = 0; i < N; i++)
   {
      if (slots[i])
         list.push_back(i);
   }
   return list;
}

std::vector<const Shaders::Database::Shader*> GetSortedShaders()
{
   std::vector<const Shaders::Database::Shader*> shaders = Shaders::Database::GetShaders();
   std::ranges::sort(shaders, {}, &Shaders::Database::Shader::hash);
   return shaders;
}
} // namespace

namespace Tools {
std::string ShaderList(const Request& request)
{
   const auto stage = request.args.find("stage");
   const bool replaced_only = GetBool(request, "replaced_only");
   const bool include_unloaded = GetBool(request, "include_unloaded");
   // ~150 bytes per entry: the default stays under an agent's tool output cap
   const uint32_t offset = GetNumber(request, "offset", 0, 0, UINT32_MAX);
   const uint32_t limit = GetNumber(request, "limit", 200, 1, 100000);
   Replies::ShaderList reply;
   reply.ignored_args = GetIgnoredArgs(request, {"stage", "replaced_only", "include_unloaded", "offset", "limit"});
   for (const Shaders::Database::Shader* shader : GetSortedShaders())
   {
      reply.loaded++;
      const bool live = shader->objects != 0;
      reply.live += live;
      const bool replaced = live && IsReplaced(shader->hash);
      if ((!live && (!include_unloaded || replaced_only)) || (replaced_only && !replaced) ||
         (stage != request.args.end() && _stricmp(stage->second.c_str(), std::string(GetStageName(shader->stage)).c_str()) != 0))
         continue;
      if (reply.matched++ < offset || reply.shaders.size() >= limit)
         continue;
      Replies::Shader& entry = reply.shaders.emplace_back();
      entry.hash = FormatHash(shader->hash);
      entry.name = GetName(*shader);
      if (!shader->dxvk_key.empty())
         entry.dxvk_key = shader->dxvk_key;
      entry.stage = GetStageName(shader->stage);
      if (!live)
         entry.live = false;
      entry.pipelines = shader->objects;
      entry.replaced = replaced ? "file" : "none";
      entry.version = shader->target;
      entry.bytes = shader->size;
      if (shader->reflection.found)
      {
         entry.cbs = ToList(shader->reflection.constant_buffers);
         entry.srvs = ToList(shader->reflection.shader_resources);
         entry.uavs = ToList(shader->reflection.unordered_access);
         entry.rtvs = ToList(shader->reflection.render_targets);
         entry.samplers = ToList(shader->reflection.samplers);
      }
   }
   reply.offset = offset;
   reply.returned = uint32_t(reply.shaders.size());
   return Utils::Json::Write(reply);
}

// Until the draws take what was published: a present sees the change, and jobs may make pipelines for it. False if it took too long, or without
// a present for `paused_ms`.
bool WaitForVariants(uint32_t timeout_ms, uint32_t paused_ms)
{
   const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
   uint32_t idle = 0;
   bool presents = true;
   const auto step = [&]() -> std::optional<std::string> {
      presents = true;
      const System::Jobs::Status status = System::Jobs::GetStatus();
      idle = status.running == 0 && status.queued == 0 ? idle + 1 : 0;
      // Two presents in a row without jobs: the first one may only have been about to queue some
      return idle > 1 ? std::optional(std::string()) : std::nullopt;
   };
   // The jobs have a low priority: a busy PC takes seconds for a few pipelines
   while (std::exchange(presents, false) && !IsClientGone())
   {
      const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      if (left <= 0)
         return false;
      if (RunAtPresents(step, std::min(uint32_t(left), paused_ms)).empty())
         return true;
   }
   return false;
}

// The answer is right without it: a paused game takes the choice when it goes on
constexpr uint32_t PAUSED_MS = 1000;

std::string ShaderState(const Request& request)
{
   const std::shared_ptr<Shaders::Store> store = Shaders::GetShownStore();
   const auto get_variants = [&](uint32_t hash) { return store ? Shaders::Variants::GetVariants(*store, hash) : std::vector<Shaders::Variants::Variant>(); };
   if (request.args.contains("hash"))
   {
      const std::optional<uint32_t> hash = GetHash(request);
      if (!hash)
         return Error("'hash' is a shader hash, like 0x12345678");
      Replies::ShaderState reply;
      if (store)
         reply.api = std::string(GetName(store->api));
      reply.ignored_args = GetIgnoredArgs(request, {"hash", "disasm", "variant", "action"});
      reply.hash = FormatHash(*hash);
      Shaders::Database::Shader* shader = Shaders::Database::Find(*hash);
      const auto wanted = request.args.find("variant"), action = request.args.find("action");
      if (!shader && (wanted != request.args.end() || action != request.args.end()))
         return Error(std::format("shader {} was never created by the game", FormatHash(*hash)));
      // Ahead of the first change: a refused call changes nothing
      if (action != request.args.end())
      {
         if (action->second != "normal" && action->second != "skip" && action->second != "purple")
            return Error("'action' is normal, skip or purple");
         if (action->second == "purple" && !Shaders::Variants::CanDrawPurple(store.get(), shader->stage))
            return Error("purple is for pixel and compute shaders, on D3D11 and Vulkan");
      }
      // The trace's variant picker: what the hash's binds take from now on, "auto" to clear it
      if (wanted != request.args.end())
      {
         constexpr std::array CHOICES = {Shaders::Variants::Choice::Auto, Shaders::Variants::Choice::Original, Shaders::Variants::Choice::File,
            Shaders::Variants::Choice::Patch};
         const auto choice = std::ranges::find(CHOICES, wanted->second, [](Shaders::Variants::Choice choice) { return Shaders::Variants::GetName(choice); });
         if (choice == CHOICES.end())
            return Error("'variant' is auto, original, file or patch");
         shader->forced_variant = *choice;
         Shaders::Variants::MarkChoiceChanged();
         reply.applied = WaitForVariants(GetTimeout(request), PAUSED_MS);
      }
      // And its action
      if (action != request.args.end())
      {
         shader->skip_draws = action->second == "skip";
         Shaders::Variants::SetDrawPurple(*shader, action->second == "purple");
         reply.applied = WaitForVariants(GetTimeout(request), PAUSED_MS);
      }
      if (shader)
      {
         reply.action = shader->skip_draws ? "skip" : shader->draw_purple ? "purple"
                                                                          : "normal";
         if (std::string error = shader->draw_purple ? Shaders::Variants::Vulkan::GetPurpleError(*hash) : std::string(); !error.empty())
            reply.action_error = std::move(error);
         reply.name = GetName(*shader);
         reply.stage = std::string(GetStageName(shader->stage));
         if (!shader->dxvk_key.empty())
            reply.dxvk_key = shader->dxvk_key;
         if (const Shaders::DxvkBindings::Shader* dxvk = Shaders::DxvkBindings::Find(*hash))
         {
            if (std::string constants = Shaders::DxvkBindings::DescribeConstants(dxvk->layout); !constants.empty())
               reply.dxvk_constants = std::move(constants);
            if (!dxvk->layout.constants_error.empty())
               reply.dxvk_constants_error = dxvk->layout.constants_error;
         }
         reply.pipelines = shader->objects;
         reply.forced = Shaders::Variants::GetName(shader->forced_variant.load());
      }
      const std::vector<Shaders::Variants::Variant> variants = get_variants(*hash);
      for (const Shaders::Variants::Variant& variant : variants)
      {
         if (variant.compiled)
            reply.variants.emplace_back(Shaders::Variants::GetName(variant.source));
      }
      reply.replaced = reply.pipelines && IsReplaced(*hash) ? "file" : "none";
      if (!variants.empty())
      {
         const Shaders::Variants::Variant* replacement = &variants.front();
         const auto bound = Shaders::Variants::GetBound(*store, *hash, *replacement);
         Replies::ReplacementFile& file = reply.custom_shader.emplace();
         file.file = replacement->file;
         file.compilation_failed = replacement->failed;
         file.compilation_errors = replacement->messages;
         if (!bound)
            file.binding_error = bound.error();
         const std::shared_ptr<const Shaders::CompiledShader>& compiled = bound && *bound ? *bound : replacement->compiled;
         if (GetBool(request, "disasm") && compiled)
            file.disasm = Shaders::Compiler::Disassemble(compiled->bytecode).value_or("disassembly failed");
      }
      return Utils::Json::Write(reply);
   }
   Replies::ShaderStates reply;
   if (store)
      reply.api = std::string(GetName(store->api));
   reply.ignored_args = GetIgnoredArgs(request, {"hash", "disasm", "variant"});
   reply.compilation_errors = Shaders::GetLastBuild().errors;
   reply.loaded = Shaders::Variants::IsLoaded();
   for (const Shaders::Database::Shader* shader : GetSortedShaders())
   {
      if (!shader->objects || !IsReplaced(shader->hash))
         continue;
      const std::vector<Shaders::Variants::Variant> variants = get_variants(shader->hash);
      reply.replaced.push_back({FormatHash(shader->hash), std::string(GetStageName(shader->stage)), std::string(variants.empty() ? "file" : Shaders::Variants::GetName(variants.front().source)), variants.empty() ? std::string() : variants.front().file});
   }
   return Utils::Json::Write(reply);
}

std::string DumpShader(const Request& request)
{
   const std::optional<uint32_t> hash = GetHash(request);
   if (!hash)
      return Error("dump_shader takes a 'hash', like 0x12345678");
   const Shaders::Database::Shader* shader = Shaders::Database::Find(*hash);
   if (!shader)
      return Error(std::format("shader {} was never created by the game", FormatHash(*hash)));
   const std::filesystem::path file = Shaders::Database::Dump(*shader);
   if (file.empty())
      return Error(std::format("couldn't write {} to {}", FormatHash(*hash), Utils::Strings::ToUtf8(System::Paths::GetShaderDump())));
   Replies::DumpShader reply;
   reply.file = Utils::Strings::ToUtf8(file);
   if (!shader->dxvk_key.empty())
      reply.dxvk_key = shader->dxvk_key;
   if (GetBool(request, "decompile"))
   {
      const Shaders::StoredCode::View original = shader->bytecode.Read();
      Shaders::Decompiler::Result result = Shaders::Decompiler::Decompile(*hash, "original", {original.Get().begin(), original.Get().end()});
      reply.decompiler = std::move(result.tool);
      if (result.state == Shaders::Decompiler::State::Ready)
         reply.decompiled = Utils::Strings::ToUtf8(Shaders::Decompiler::GetFile(*hash, "original"));
      else
         reply.decompile_error = std::move(result.error);
   }
   reply.ignored_args = GetIgnoredArgs(request, {"hash", "decompile"});
   return Utils::Json::Write(reply);
}

std::string DumpStats(const Request& request)
{
   if (!Trace::Stats::HasData())
      return Error("no D3D12 or Vulkan device: D3D11 has no stats");
   return RunOnRenderThread(
      [] {
         const std::filesystem::path path = Trace::Stats::Write();
         return Utils::Json::Write(Replies::Stats{.path = Utils::Strings::ToUtf8(path), .note = "written by a background job, ready within a frame or two"});
      },
      GetTimeout(request));
}

// Waits on the pipe thread for the requested reload's build.
std::string ReloadShaders(const Request& request)
{
   const bool unload = GetBool(request, "unload");
   const uint32_t timeout = GetTimeout(request);
   const uint64_t previous_build = Shaders::GetLastBuild().id;
   const std::string requested = RunOnRenderThread(
      [unload] {
         unload ? Shaders::Unload() : Shaders::Load();
         return std::string();
      },
      timeout);
   if (!requested.empty())
      return requested;
   const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout);
   const auto get_error = [timeout] { return Error(std::format("the shaders didn't finish compiling in {} ms (see luma_status)", timeout)); };
   while (!unload && Shaders::GetLastBuild().id == previous_build)
   {
      if (std::chrono::steady_clock::now() > deadline || IsClientGone())
         return get_error();
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
   }
   const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
   if (!WaitForVariants(uint32_t(std::max<int64_t>(left, 1)), timeout))
      return get_error();
   Replies::ReloadShaders reply;
   reply.loaded = Shaders::Variants::IsLoaded();
   for (const Shaders::Database::Shader* shader : Shaders::Database::GetShaders())
      reply.replaced += shader->objects && IsReplaced(shader->hash);
   reply.compilation_errors = Shaders::GetLastBuild().errors;
   reply.ignored_args = GetIgnoredArgs(request, {"unload"});
   return Utils::Json::Write(reply);
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
