#include "Passes.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "Luma.hpp"
#include "PassesCases.hpp"
#include "Shaders/Shaders.hpp"
#include "System/Modules.hpp"

// Luma's passes with buffers, depths, samplers and resolves, in place of nothing: before the app's first draw of a frame
using namespace Luma;
using Draw::Vulkan::BufferBinding;
using Draw::Vulkan::ComputePass;
using Draw::Vulkan::FullscreenPass;
using Game::DrawResult;
using Resources::Database::Vulkan::Image;
namespace Database = Resources::Database;

namespace {
std::array<uint32_t, 1> draw_hash;
PassCase current = PassCase::Off;
PassResources game;
int draws = 0;
int result = -1; // Of the case's passes in the frame, -1 if their call never came

constexpr std::array<std::string_view, 10> ENTRIES = {
   "depth_vs", "writing_vs", "color_ps", "nothing_ps", "gradient_ps", "read_ps", "buffers_ps", "buffers_cs", "samplers_ps", "samplers_cs"};
constexpr std::array<std::string_view, 10> SHADERS = {"PassesTest_Depth_VS", "PassesTest_Writing_VS", "PassesTest_Color_PS", "PassesTest_Nothing_PS", "PassesTest_Gradient_PS",
   "PassesTest_Read_PS", "PassesTest_Buffers_PS", "PassesTest_Buffers_CS", "PassesTest_Samplers_PS", "PassesTest_Samplers_CS"};

using Define = std::pair<std::string_view, std::string_view>;
constexpr std::array EXPOSURE_DEFINES = {Define("MSAA_RESOLVE_EXPOSURE", "1"), Define("MSAA_RESOLVE_ALPHA_MIN", "1")};
constexpr std::array CONSTANTS_DEFINES = {Define("MSAA_RESOLVE_EXPOSURE", "2")};
constexpr std::array GAMMA_DEFINES = {Define("MSAA_RESOLVE_GAMMA", "2.2")};
constexpr std::array FILTER_DEFINES = {Define("MSAA_RESOLVE_FILTER_RADIUS", "1.5")};
constexpr std::array FIRST_DEFINES = {Define("MSAA_RESOLVE_DEPTH", "1")};
constexpr std::array MIN_DEFINES = {Define("MSAA_RESOLVE_DEPTH", "2")};
constexpr std::array MAX_DEFINES = {Define("MSAA_RESOLVE_DEPTH", "3")};

struct Resolve
{
   std::string_view name;
   std::span<const Define> defines;
};

// From PassCase::Resolve on
constexpr std::array<Resolve, 8> RESOLVES = {{{"PassesTest_Resolve", {}}, {"PassesTest_ResolveExposure", EXPOSURE_DEFINES}, {"PassesTest_ResolveConstants", CONSTANTS_DEFINES},
   {"PassesTest_ResolveGamma", GAMMA_DEFINES}, {"PassesTest_ResolveFilter", FILTER_DEFINES}, {"PassesTest_ResolveDepthFirst", FIRST_DEFINES}, {"PassesTest_ResolveDepthMin", MIN_DEFINES},
   {"PassesTest_ResolveDepthMax", MAX_DEFINES}}};

struct Constants
{
   std::array<float, 4> color = PASS_COLOR;
   std::array<float, 4> depth = {PASS_DEPTH};
};

constexpr Constants CONSTANTS;

std::span<const std::byte> GetConstants()
{
   return std::as_bytes(std::span(&CONSTANTS, 1));
}

Image ToImage(const PassImage& image)
{
   const bool is_depth = (image.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
   return {.image = image.image,
      .format = image.format,
      .extent = {image.size, image.size, 1},
      .range = {VkImageAspectFlags(is_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1},
      .samples = image.samples,
      .usage = image.usage,
      .layout = image.layout};
}

BufferBinding GetBinding(uint32_t slot, const BufferPart& part, VkFormat format = VK_FORMAT_UNDEFINED)
{
   return {slot, {game.data, part.offset, part.size}, format};
}

std::array<BufferBinding, 4> GetReadBuffers()
{
   return {GetBinding(1, ITEMS), GetBinding(2, RAW), GetBinding(3, TEXELS, VK_FORMAT_R8G8B8A8_UNORM), GetBinding(4, NUMBERS, VK_FORMAT_R32_UINT)};
}

std::array<BufferBinding, 3> GetWrittenBuffers()
{
   return {GetBinding(1, WRITTEN_ITEMS), GetBinding(2, WRITTEN_RAW), GetBinding(3, WRITTEN_TEXELS, VK_FORMAT_R32G32B32A32_SFLOAT)};
}

VkSamplerCreateInfo GetSamplerInfo(VkFilter filter, VkSamplerAddressMode address)
{
   return {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = filter, .minFilter = filter, .addressModeU = address, .addressModeV = address, .addressModeW = address};
}

// A pass over the first rows
FullscreenPass GetPass(std::string_view name, uint64_t pixel_shader, const Image& target)
{
   return {.name = name,
      .vertex_shader = "PassesTest_Depth_VS"_h,
      .pixel_shader = pixel_shader,
      .inputs = {.constants = GetConstants()},
      .target = target,
      .viewport_size = {PASS_SIZE, PASS_ROWS}};
}

bool RunBuffers(VkCommandBuffer commands, const Image& target)
{
   const auto read = GetReadBuffers();
   const auto written = GetWrittenBuffers();
   FullscreenPass pass = GetPass("PassesTest buffers", "PassesTest_Buffers_PS"_h, target);
   pass.inputs.buffers = read;
   pass.outputs[4] = ToImage(game.output);
   pass.written_buffers = written;
   return Draw::Vulkan::DrawFullscreen(commands, pass);
}

bool RunBuffersDispatch(VkCommandBuffer commands)
{
   const auto read = GetReadBuffers();
   const auto written = GetWrittenBuffers();
   ComputePass pass = {.name = "PassesTest buffers compute",
      .shader = "PassesTest_Buffers_CS"_h,
      .inputs = {.buffers = read},
      .written_buffers = written,
      .groups = {PASS_SIZE / 4, PASS_ROWS / 4, 1}};
   pass.outputs[4] = ToImage(game.output);
   return Draw::Vulkan::DispatchCompute(commands, pass);
}

bool RunDepthRead(VkCommandBuffer commands, const Image& target, const Image& depth)
{
   FullscreenPass pass = GetPass("PassesTest depth", "PassesTest_Read_PS"_h, target);
   pass.inputs.sources = {&depth, 1};
   pass.depth = {.image = depth, .compare = VK_COMPARE_OP_LESS};
   return Draw::Vulkan::DrawFullscreen(commands, pass);
}

bool RunLumaDepth(const Game::Vulkan::Call& call, const Image& target)
{
   const auto depth = Database::GetTexture(call.device, "passes_depth"_h, PASS_SIZE, PASS_SIZE, VK_FORMAT_D32_SFLOAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
   if (!depth)
      return false;
   FullscreenPass write = GetPass("PassesTest own depth", "PassesTest_Gradient_PS"_h, {});
   write.depth = {.image = *depth, .write = true};
   FullscreenPass test = GetPass("PassesTest own depth, tested", "PassesTest_Color_PS"_h, target);
   test.depth = {.image = *depth, .compare = VK_COMPARE_OP_GREATER};
   return Draw::Vulkan::DrawFullscreen(call.command_buffer, write) && Draw::Vulkan::DrawFullscreen(call.command_buffer, test);
}

// The caller's in place of the first one and at a register of its own, Luma's in between
bool RunSamplers(const Game::Vulkan::Call& call, const Image& target)
{
   const Image source = ToImage(game.source);
   const VkSampler repeat = Draw::Vulkan::GetSampler(call.device, GetSamplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT));
   const VkSampler mirror = Draw::Vulkan::GetSampler(call.device, GetSamplerInfo(VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT));
   if (repeat == VK_NULL_HANDLE || mirror == VK_NULL_HANDLE || repeat == mirror ||
      repeat != Draw::Vulkan::GetSampler(call.device, GetSamplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT)))
      return false;
   // A filter's is the one of its info
   VkSamplerCreateInfo clamp = GetSamplerInfo(VK_FILTER_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
   clamp.maxLod = VK_LOD_CLAMP_NONE;
   const VkSampler point = Draw::Vulkan::GetSampler(call.device, VK_FILTER_NEAREST);
   if (point == VK_NULL_HANDLE || point != Draw::Vulkan::GetSampler(call.device, clamp) || point == Draw::Vulkan::GetSampler(call.device, VK_FILTER_LINEAR))
      return false;
   if (current == PassCase::SamplersDispatch)
   {
      const std::array samplers = {point, repeat, mirror};
      ComputePass pass = {.name = "PassesTest samplers compute",
         .shader = "PassesTest_Samplers_CS"_h,
         .inputs = {.sources = {&source, 1}, .samplers = samplers},
         .groups = {PASS_SIZE / 4, PASS_ROWS / 4, 1}};
      pass.outputs[4] = ToImage(game.output);
      return Draw::Vulkan::DispatchCompute(call.command_buffer, pass);
   }
   const std::array samplers = {repeat, VkSampler(VK_NULL_HANDLE), mirror};
   FullscreenPass pass = GetPass("PassesTest samplers", "PassesTest_Samplers_PS"_h, target);
   pass.inputs.sources = {&source, 1};
   pass.inputs.samplers = samplers;
   return Draw::Vulkan::DrawFullscreen(call.command_buffer, pass);
}

bool RunResolve(VkCommandBuffer commands, PassCase resolve, const Image& target, const Image& depth)
{
   const bool is_depth = resolve >= PassCase::ResolveDepthFirst;
   return Draw::Vulkan::ResolveMSAA(commands,
      {.pixel_shader = Utils::Hash::Name(RESOLVES[size_t(resolve) - size_t(PassCase::Resolve)].name),
         .source = ToImage(is_depth ? game.sample_depths : game.samples),
         .target = is_depth ? depth : target,
         .exposure = resolve == PassCase::ResolveExposure ? ToImage(game.exposure) : Image(),
         .exposure_constants = resolve == PassCase::ResolveConstants ? std::as_bytes(std::span(PASS_EXPOSURE)) : std::span<const std::byte>()});
}

// Each of them with one thing wrong. True if none ran.
bool RunRefused(const Game::Vulkan::Call& call, const Image& target, const Image& depth)
{
   const VkCommandBuffer commands = call.command_buffer;
   bool ran = false;
   const auto run_buffers = [&](std::string_view name, const auto& change) {
      auto read = GetReadBuffers();
      auto written = GetWrittenBuffers();
      change(read, written);
      FullscreenPass pass = GetPass(name, "PassesTest_Buffers_PS"_h, target);
      pass.inputs.buffers = read;
      pass.outputs[4] = ToImage(game.output);
      pass.written_buffers = written;
      ran |= Draw::Vulkan::DrawFullscreen(commands, pass);
   };
   run_buffers("refused: missing", [](auto& read, auto&) { read[0].slot = 9; });
   run_buffers("refused: overlapping", [](auto& read, auto& written) { written[1].buffer = read[0].buffer; });
   run_buffers("refused: too long", [](auto&, auto& written) { written[2].buffer.size = DATA_SIZE; });
   run_buffers("refused: unusable", [](auto& read, auto&) { read[1].buffer.buffer = game.unusable; });
   run_buffers("refused: misaligned", [](auto& read, auto&) { read[1].buffer.offset++; });
   run_buffers("refused: numbers", [](auto& read, auto&) { read[3].format = VK_FORMAT_R32_SFLOAT; });
   run_buffers("refused: no format", [](auto& read, auto&) { read[2].format = VK_FORMAT_UNDEFINED; });
   run_buffers("refused: whole", [](auto& read, auto&) { read[0].buffer.size = VK_WHOLE_SIZE; });

   FullscreenPass pass = GetPass("refused: written depth", "PassesTest_Read_PS"_h, target);
   pass.inputs.sources = {&depth, 1};
   pass.depth = {.image = depth, .write = true};
   ran |= Draw::Vulkan::DrawFullscreen(commands, pass);
   pass = GetPass("refused: output", "PassesTest_Color_PS"_h, target);
   pass.outputs[4] = target;
   ran |= Draw::Vulkan::DrawFullscreen(commands, pass);
   ran |= Draw::Vulkan::DrawFullscreen(commands, GetPass("refused: no target", "PassesTest_Color_PS"_h, {}));
   pass = GetPass("refused: depth", "PassesTest_Color_PS"_h, target);
   pass.depth = {.image = ToImage(game.source)};
   ran |= Draw::Vulkan::DrawFullscreen(commands, pass);
   pass = GetPass("refused: vertex shader", "PassesTest_Color_PS"_h, target);
   pass.vertex_shader = "PassesTest_Writing_VS"_h;
   ran |= Draw::Vulkan::DrawFullscreen(commands, pass);
   const Image source = ToImage(game.source);
   pass = GetPass("refused: sampler", "PassesTest_Samplers_PS"_h, target);
   pass.inputs.sources = {&source, 1};
   ran |= Draw::Vulkan::DrawFullscreen(commands, pass);
   ran |= Draw::Vulkan::ResolveMSAA(commands, {.pixel_shader = "PassesTest_Resolve"_h, .source = source, .target = target});

   constexpr VkSamplerReductionModeCreateInfo CHAIN = {.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO, .reductionMode = VK_SAMPLER_REDUCTION_MODE_MIN};
   VkSamplerCreateInfo chained = GetSamplerInfo(VK_FILTER_LINEAR, VK_SAMPLER_ADDRESS_MODE_REPEAT);
   chained.pNext = &CHAIN;
   return !ran && Draw::Vulkan::GetSampler(call.device, chained) == VK_NULL_HANDLE;
}

bool Run(const Game::Vulkan::Call& call)
{
   const VkCommandBuffer commands = call.command_buffer;
   const Image target = Database::Vulkan::FindBoundTarget(commands, 0), depth = Database::Vulkan::FindBoundDepth(commands);
   switch (current)
   {
   case PassCase::BuffersDraw: return RunBuffers(commands, target);
   case PassCase::BuffersDispatch: return RunBuffersDispatch(commands);
   case PassCase::DepthTest:
   case PassCase::DepthWrite:
   {
      FullscreenPass pass = GetPass("PassesTest depth test", "PassesTest_Color_PS"_h, target);
      pass.depth = {.image = depth, .write = current == PassCase::DepthWrite, .compare = VK_COMPARE_OP_LESS};
      return Draw::Vulkan::DrawFullscreen(commands, pass);
   }
   case PassCase::DepthRead: return RunDepthRead(commands, target, depth);
   case PassCase::DepthOnly:
   {
      FullscreenPass pass = GetPass("PassesTest depth alone", "PassesTest_Nothing_PS"_h, {});
      pass.depth = {.image = depth, .write = true};
      return Draw::Vulkan::DrawFullscreen(commands, pass);
   }
   case PassCase::LumaDepth: return RunLumaDepth(call, target);
   case PassCase::SamplersDraw:
   case PassCase::SamplersDispatch: return RunSamplers(call, target);
   case PassCase::Refused: return RunRefused(call, target, depth);
   case PassCase::Last:
      return RunResolve(commands, PassCase::ResolveDepthMin, target, depth) && RunBuffers(commands, target) && RunBuffersDispatch(commands) && RunDepthRead(commands, target, depth) && RunSamplers(call, target);
   default: return RunResolve(commands, current, target, depth);
   }
}

bool IsOfDraw(PassCase pass)
{
   return pass != PassCase::Off && pass != PassCase::Copy && pass != PassCase::CopyOff;
}

// The second one of the frame stays the game's, with the state of the first
DrawResult OnDraw(const Game::Vulkan::Call& call)
{
   if (draws++ == 0 && IsOfDraw(current))
      result = Run(call);
   return DrawResult::None;
}

bool OnCopy(VkCommandBuffer commands, const Game::Vulkan::CopyCall& call)
{
   const auto* resolve = std::get_if<const VkResolveImageInfo2*>(&call);
   if (!resolve || current != PassCase::Copy)
      return false;
   Image target = ToImage(game.samples);
   target.image = (*resolve)->dstImage;
   target.layout = (*resolve)->dstImageLayout;
   target.samples = VK_SAMPLE_COUNT_1_BIT;
   result = RunResolve(commands, PassCase::Resolve, target, {});
   return result != 0;
}

uint32_t HashFile(const wchar_t* name)
{
   std::ifstream file(System::Modules::GetPath(nullptr).parent_path() / name, std::ios::binary);
   const std::vector<char> code((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
   return Utils::Hash::CRC32({reinterpret_cast<const uint8_t*>(code.data()), code.size()});
}
} // namespace

extern "C" __declspec(dllexport) bool LumaPassesReady(VkDevice device)
{
   const auto has = [&](std::string_view name) { return Database::HasShader(device, Utils::Hash::Name(name)); };
   return has("Copy_VS") && std::ranges::all_of(SHADERS, has) && std::ranges::all_of(RESOLVES, has, &Resolve::name);
}

extern "C" __declspec(dllexport) void LumaPassesSet(int pass, const PassResources* resources)
{
   current = PassCase(pass);
   game = *resources;
   draws = 0;
   result = -1;
}

extern "C" __declspec(dllexport) int LumaPassesResult()
{
   return result;
}

void InitPasses()
{
   for (size_t i = 0; i < SHADERS.size(); i++)
   {
      const std::string_view stage = SHADERS[i].substr(SHADERS[i].size() - 2);
      Shaders::Files::AddCustom({.name = SHADERS[i], .file = "Luma_PassesTest.hlsl", .target = stage == "VS" ? "vs_5_0" : (stage == "PS" ? "ps_5_0" : "cs_5_0"), .entry = ENTRIES[i]});
   }
   for (const auto& [name, defines] : RESOLVES)
      Shaders::Files::AddCustom({.name = name, .file = "Core/Luma_MSAAResolve_PS.hlsl", .target = "ps_5_0", .defines = defines});
   Database::RegisterRuntimeTexture("passes_depth");
   draw_hash = {HashFile(L"PassesPS.spv")};
   Game::SetEvents(Game::Vulkan::Events{.on_shader_draw = {{draw_hash, &OnDraw}}, .on_copy = &OnCopy});
}
