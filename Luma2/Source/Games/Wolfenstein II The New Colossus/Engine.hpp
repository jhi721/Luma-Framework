#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "ResolutionScale.hpp"
#include "System/MemoryScan.hpp"

// The engine's code that a scaled scene needs changed, by its bytes in the executable. All of it is found and checked before anything is written.
namespace Wolfenstein2 {
struct Engine
{
   using SetCVar = bool (*)(void* cvar, const char* value, bool force);

   // Calls (E8) to replace
   std::byte* frame_call = nullptr; // In the main thread's frame, after the render thread is done with the last one
   std::byte* scale_call = nullptr; // At the end of the render thread's frame: the next one's scale
   std::byte* taa_call = nullptr; // Of the post process, on the thread that records it
   std::array<std::byte*, 3> downsample_calls = {}; // The ones after the TAA that read a scaled image
   std::byte* phase_mask = nullptr; // Of the frame counter, for the jitter: after `frame_call`, on the same thread

   float* scale = nullptr; // Current X and Y
   const std::byte* is_scale_frozen = nullptr;
   uint64_t* gpu_time = nullptr; // Of the last frame that is known, in microseconds. 0 while it's written.
   const std::byte* const* cvars = nullptr; // The first of a list
   SetCVar set_cvar = nullptr;
};

constexpr std::byte VANILLA_PHASE_MASK{7};
constexpr int32_t TSSAA = 6, LAST_TSSAA = 9; // "r_antialiasing"

namespace Patterns {
using Luma::System::Memory::ANY;
using Luma::System::Memory::BytePattern;
// clang-format off
// call [rax + ?]; call; inc dword [rbx + 0x18]
constexpr std::array<BytePattern, 14> FRAME = {{0xFF, 0x90, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0xFF, 0x43, 0x18}};
constexpr size_t FRAME_CALL = 6;
constexpr std::array<BytePattern, 17> FRAME_TARGET = {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x63, 0x05, ANY, ANY, ANY, ANY}};
// call; mov [?], rax; call; mov [rbp + 1], dil
constexpr std::array<BytePattern, 21> FRAME_START = {{0xE8, ANY, ANY, ANY, ANY, 0x48, 0x89, 0x05, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0x40, 0x88, 0x7D, 0x01}};
constexpr size_t FRAME_START_CALL = 12;
constexpr std::array<BytePattern, 46> FRAME_START_TARGET = {{
   0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x15, ANY, ANY, ANY, ANY, 0x8D, 0x5A, 0xFF, 0x48, 0x63, 0xFB, 0x85, 0xDB, 0x78, 0x5B, 0x4C, 0x8B, 0x05, ANY, ANY, ANY, ANY,
   0x49, 0x8B, 0x0C, 0xF8, 0x48, 0x8B, 0x41, 0x50, 0x83, 0xB8, 0xF8, 0x02, 0x00
}};
// movzx ecx, byte [rbx + 0x18]; and cl, 7; mov rax, [rsi]; mov [rax + 0x692], cl
constexpr std::array<BytePattern, 16> PHASE = {{0x0F, 0xB6, 0x4B, 0x18, 0x80, 0xE1, 0x07, 0x48, 0x8B, 0x06, 0x88, 0x88, 0x92, 0x06, 0x00, 0x00}};
constexpr size_t PHASE_MASK = 6;
// mov byte [r14 + 0x2BB], dil; call [SetEvent]; call
constexpr std::array<BytePattern, 14> SCALE = {{0x41, 0x88, 0xBE, 0xBB, 0x02, 0x00, 0x00, 0xFF, 0x15, ANY, ANY, ANY, ANY, 0xE8}};
constexpr size_t SCALE_CALL = 13;
// cmp byte [frozen], 0; jne; movsd xmm0, [scale]
constexpr std::array<BytePattern, 21> SCALE_TARGET = {{0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x85, ANY, ANY, ANY, ANY, 0xF2, 0x0F, 0x10, 0x05, ANY, ANY, ANY, ANY}};
constexpr size_t SCALE_FROZEN = 2, SCALE_CURRENT = 17;
// cvttss2si rax, xmm0; add rax, rcx; xor ecx, ecx; mov [gpu time], rax
constexpr std::array<BytePattern, 17> GPU_TIME = {{0xF3, 0x48, 0x0F, 0x2C, 0xC0, 0x48, 0x03, 0xC1, 0x33, 0xC9, 0x48, 0x89, 0x05, ANY, ANY, ANY, ANY}};
constexpr size_t GPU_TIME_OFFSET = 13;
// mov rdx, rsi; mov rcx, rbx; call; cmp byte [rsi + 0x18], 0
constexpr std::array<BytePattern, 15> TAA = {{0x48, 0x8B, 0xD6, 0x48, 0x8B, 0xCB, 0xE8, ANY, ANY, ANY, ANY, 0x80, 0x7E, 0x18, 0x00}};
constexpr size_t TAA_CALL = 6;
constexpr std::array<BytePattern, 26> TAA_TARGET = {{
   0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00
}};
constexpr std::array<BytePattern, 27> TAA_CONSTANTS = {{
   0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0x28, 0xFF, 0xFF, 0xFF, 0x48
}};
// The post process's, the exposure's first one and the bloom's, to their call
constexpr std::array<BytePattern, 13> DOWNSAMPLE = {{0x44, 0x88, 0x75, 0x05, 0xC6, 0x45, 0x06, 0x00, 0x48, 0x8D, 0x4D, 0xDF, 0xE8}};
constexpr std::array<BytePattern, 27> EXPOSURE_DOWNSAMPLE = {{
   0x66, 0xC7, 0x45, 0xF4, 0x00, 0x00, 0x48, 0x8B, 0x48, 0x30, 0x48, 0x89, 0x4D, 0xE8, 0x48, 0x8D, 0x4D, 0xD0, 0x44, 0x88, 0x45, 0xF6, 0xC6, 0x45, 0xF7, 0x00, 0xE8
}};
// lea rcx, [rbp - 9]; mov [rbp + 0x17], al; mov [rbp + 0x1C], al; call
constexpr std::array<BytePattern, 11> BLOOM_DOWNSAMPLE = {{0x48, 0x8D, 0x4D, 0xF7, 0x88, 0x45, 0x17, 0x88, 0x45, 0x1C, 0xE8}};
constexpr std::array<BytePattern, 13> DOWNSAMPLE_TARGET = {{0x4C, 0x8B, 0xDC, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56}};
// mov rbx, [list]; mov edi, edx; test rbx, rbx
constexpr std::array<BytePattern, 22> CVAR_LIST = {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x1D, ANY, ANY, ANY, ANY, 0x8B, 0xFA, 0x48, 0x85, 0xDB}};
constexpr size_t CVAR_LIST_OFFSET = 13;
constexpr std::array<BytePattern, 51> SET_CVAR = {{
   0x40, 0x57, 0xB8, 0x60, 0x40, 0x00, 0x00, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x2B, 0xE0, 0x48, 0xC7, 0x44, 0x24, 0x50, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x9C, 0x24, 0x70, 0x40, 0x00, 0x00,
   0x48, 0x89, 0xB4, 0x24, 0x78, 0x40, 0x00, 0x00, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x48, 0x8D, 0x35, ANY, ANY
}};
// mov [?], rax; call; call; call; mov eax, [?]; cmp [?], eax
constexpr std::array<BytePattern, 30> RESIZE = {{
   0x48, 0x89, 0x05, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x39, 0x05
}};
constexpr size_t RESIZE_CALL = 12;
constexpr std::array<BytePattern, 36> RESIZE_TARGET = {{
   0x40, 0x53, 0x55, 0x41, 0x54, 0x41, 0x56, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x8D, 0x1D, ANY, ANY, ANY, ANY, 0x48, 0x3B, 0xC3, 0x0F, 0x85, ANY, ANY, ANY, ANY, 0x8B, 0x2D
}};
// movss xmm11, [1.0]; xorps xmm6, xmm6; cvtdq2ps xmm7, xmm7; lea r14d, [rdi + 3]; mulss xmm7, [0.5]; test ebx, ebx; jns; xor eax, eax
constexpr std::array<BytePattern, 33> MODEL_DETAIL = {{
   0xF3, 0x44, 0x0F, 0x10, 0x1D, ANY, ANY, ANY, ANY, 0x0F, 0x57, 0xF6, 0x0F, 0x5B, 0xFF, 0x44, 0x8D, 0x77, 0x03, 0xF3, 0x0F, 0x59, 0x3D, ANY, ANY, ANY, ANY, 0x85, 0xDB, 0x79, 0x04, 0x33, 0xC0
}};
constexpr size_t MODEL_DETAIL_OFFSET = 23;
// xor r9d, r9d; mov rcx, rsi; cmp [r_shadingRate], r9d; je
constexpr std::array<BytePattern, 15> SHADING_RATE_SCENE = {{0x45, 0x33, 0xC9, 0x48, 0x8B, 0xCE, 0x44, 0x39, 0x0D, ANY, ANY, ANY, ANY, 0x0F, 0x84}};
constexpr std::array<BytePattern, 19> SHADING_RATE_COMPUTE = {{0x48, 0x8B, 0xC4, 0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x84}};
// clang-format on
} // namespace Patterns

// Null unless the pattern is in the module exactly once
inline std::byte* FindOnly(std::span<const Luma::System::Memory::BytePattern> pattern, HMODULE module)
{
   const std::vector<std::byte*> found = Luma::System::Memory::ScanModuleForPattern(pattern, module);
   return found.size() == 1 ? found[0] : nullptr;
}

inline std::byte* FollowOffset(std::byte* offset)
{
   int32_t distance;
   std::memcpy(&distance, offset, sizeof(distance));
   return offset + sizeof(distance) + distance;
}

// The post process's data, made for each frame, and what the TAA gets with it
namespace FrameData {
constexpr size_t ASYNCHRONOUS = 0xC, MODES = 0x20, VIEW = 0x28, FRACTION = 0x1A0;
constexpr size_t ANTI_ALIASING = 0xBC; // Of the modes
constexpr size_t VIEW_PHASE = 0x672;
} // namespace FrameData

// A downsample's arguments
constexpr size_t SOURCE_SCALED = 0x20, TARGET_SCALED = 0x21;

// Whether the engine's own code has the offsets above
inline bool ReadsFrameData(const std::byte* taa_call, const std::byte* taa, const std::byte* taa_constants, const std::byte* downsample)
{
   struct Instruction
   {
      const std::byte* at = nullptr;
      std::string_view bytes;
   };

   using namespace std::string_view_literals;
   const Instruction instructions[] = {
      {taa_call - 0x21A, "\x44\x0F\xB6\x73\x0C"sv}, // movzx r14d, byte [rbx + 0xC]
      {taa + 0x79, "\xF3\x0F\x59\x81\xA0\x01\x00\x00"sv}, // mulss xmm0, [rcx + 0x1A0]
      {taa + 0x98, "\xF3\x0F\x59\x87\xA4\x01\x00\x00"sv},
      {taa_constants + 0x74, "\x4C\x8B\x69\x20"sv}, // mov r13, [rcx + 0x20]
      {taa_constants + 0xF3, "\x49\x8B\x4E\x28"sv}, // mov rcx, [r14 + 0x28]
      {taa_constants + 0x11D, "\x41\x8B\x85\xBC\x00\x00\x00"sv}, // mov eax, [r13 + 0xBC]
      {taa_constants + 0x185, "\x44\x0F\xB6\x81\x72\x06\x00\x00"sv}, // movzx r8d, byte [rcx + 0x672]
      {downsample + 0x14, "\x80\x79\x20\x00"sv}, // cmp byte [rcx + 0x20], 0
      {downsample + 0xBF, "\x80\x7F\x21\x00"sv}, // cmp byte [rdi + 0x21], 0
   };
   return std::ranges::all_of(instructions, [](const Instruction& instruction) { return std::memcmp(instruction.at, instruction.bytes.data(), instruction.bytes.size()) == 0; });
}

// What of the scene's detail the engine takes from its size. Apart from Engine: the scale works without it.
struct Detail
{
   std::byte* resize_call = nullptr; // On the render thread, before each frame: makes images again whose size changed
   std::byte* const* output = nullptr; // The output's framebuffer
   const uint2* window = nullptr;
   std::byte* model_offset = nullptr; // Of the instruction that halves the view's width, for the distances at which models lose detail
};

constexpr size_t FRAMEBUFFER_WIDTH = 4;

inline std::optional<Detail> FindDetail(HMODULE module = nullptr)
{
   using namespace std::string_view_literals;
   std::byte* const resize = FindOnly(Patterns::RESIZE, module);
   std::byte* const target = FindOnly(Patterns::RESIZE_TARGET, module);
   std::byte* const model = FindOnly(Patterns::MODEL_DETAIL, module);
   if (!resize || !target || !model || FollowOffset(resize + Patterns::RESIZE_CALL + 1) != target)
      return std::nullopt;
   constexpr size_t WINDOW = 0x43, OUTPUT = 0x66, COMPARED = 0x75;
   const auto is = [target](size_t at, std::string_view bytes) { return std::memcmp(target + at, bytes.data(), bytes.size()) == 0; };
   // mov rbx, [window]; mov rax, [output]; mov ecx, [rax + 8]; cmp [rax + 4], ebx
   if (!is(WINDOW, "\x48\x8B\x1D"sv) || !is(OUTPUT, "\x48\x8B\x05"sv) || !is(COMPARED, "\x8B\x48\x08\x39\x58\x04"sv))
      return std::nullopt;
   std::byte* const offset = model + Patterns::MODEL_DETAIL_OFFSET;
   float half;
   std::memcpy(&half, FollowOffset(offset), sizeof(half));
   if (half != 0.5f)
      return std::nullopt;
   return Detail{.resize_call = resize + Patterns::RESIZE_CALL,
      .output = reinterpret_cast<std::byte* const*>(FollowOffset(target + OUTPUT + 3)),
      .window = reinterpret_cast<const uint2*>(FollowOffset(target + WINDOW + 3)),
      .model_offset = offset};
}

// The only instructions that read "r_shadingRate" for the rate. Apart from Engine: without them ScaleControl writes the variable.
struct ShadingRate
{
   std::array<std::byte*, 3> offsets = {};
   const int32_t* own = nullptr; // The variable's number
};

inline std::optional<ShadingRate> FindShadingRate(HMODULE module = nullptr)
{
   std::byte* const scene = FindOnly(Patterns::SHADING_RATE_SCENE, module);
   std::byte* const compute = FindOnly(Patterns::SHADING_RATE_COMPUTE, module);
   if (!scene || !compute)
      return std::nullopt;
   const ShadingRate found = {.offsets = {scene + 9, compute + 0xDC, compute + 0x1F1}, .own = reinterpret_cast<const int32_t*>(FollowOffset(scene + 9))};
   for (std::byte* const offset : {found.offsets[1], found.offsets[2]})
   {
      if (std::memcmp(offset - 3, "\x44\x39\x25", 3) != 0 || reinterpret_cast<const int32_t*>(FollowOffset(offset)) != found.own) // cmp [r_shadingRate], r12d
         return std::nullopt;
   }
   return found;
}

// Why not, in a build with other code
inline std::expected<Engine, std::string_view> FindEngine(HMODULE module = nullptr)
{
   const auto find = [module](std::span<const Patterns::BytePattern> pattern) { return FindOnly(pattern, module); };
   std::byte* const frame = find(Patterns::FRAME);
   std::byte* const frame_target = find(Patterns::FRAME_TARGET);
   std::byte* const phase = find(Patterns::PHASE);
   if (!frame || !frame_target || !phase || FollowOffset(frame + Patterns::FRAME_CALL + 1) != frame_target)
      return std::unexpected("the frame");
   std::byte* const scale = find(Patterns::SCALE);
   std::byte* const scale_target = find(Patterns::SCALE_TARGET);
   if (!scale || !scale_target || FollowOffset(scale + Patterns::SCALE_CALL + 1) != scale_target)
      return std::unexpected("the resolution scale");
   std::byte* const gpu_time = find(Patterns::GPU_TIME);
   if (!gpu_time)
      return std::unexpected("the GPU time");
   std::byte* const taa = find(Patterns::TAA);
   std::byte* const taa_target = find(Patterns::TAA_TARGET);
   std::byte* const taa_constants = find(Patterns::TAA_CONSTANTS);
   std::byte* const downsample = find(Patterns::DOWNSAMPLE_TARGET);
   if (!taa || !taa_target || !taa_constants || !downsample || FollowOffset(taa + Patterns::TAA_CALL + 1) != taa_target || !ReadsFrameData(taa + Patterns::TAA_CALL, taa_target, taa_constants, downsample))
      return std::unexpected("the TAA");
   Engine engine = {.frame_call = frame + Patterns::FRAME_CALL,
      .scale_call = scale + Patterns::SCALE_CALL,
      .taa_call = taa + Patterns::TAA_CALL,
      .phase_mask = phase + Patterns::PHASE_MASK,
      .scale = reinterpret_cast<float*>(FollowOffset(scale_target + Patterns::SCALE_CURRENT)),
      .is_scale_frozen = FollowOffset(scale_target + Patterns::SCALE_FROZEN) + 1, // An immediate byte follows the offset
      .gpu_time = reinterpret_cast<uint64_t*>(FollowOffset(gpu_time + Patterns::GPU_TIME_OFFSET))};
   const std::array<std::span<const Patterns::BytePattern>, 3> callers = {Patterns::DOWNSAMPLE, Patterns::EXPOSURE_DOWNSAMPLE, Patterns::BLOOM_DOWNSAMPLE};
   for (size_t i = 0; i < callers.size(); i++)
   {
      std::byte* const caller = find(callers[i]);
      engine.downsample_calls[i] = caller ? caller + callers[i].size() - 1 : nullptr;
      if (!caller || FollowOffset(engine.downsample_calls[i] + 1) != downsample)
         return std::unexpected("the downsample");
   }
   std::byte* const list = find(Patterns::CVAR_LIST);
   std::byte* const set_cvar = find(Patterns::SET_CVAR);
   if (!list || !set_cvar)
      return std::unexpected("the console variables");
   engine.cvars = reinterpret_cast<const std::byte* const*>(FollowOffset(list + Patterns::CVAR_LIST_OFFSET));
   engine.set_cvar = reinterpret_cast<Engine::SetCVar>(set_cvar);
   return engine;
}

// The call in the main thread's loop after the engine's own frame rate limit and before it reads the input. Null in a build with other code.
inline std::byte* FindFrameStart(HMODULE module = nullptr)
{
   std::byte* const start = FindOnly(Patterns::FRAME_START, module);
   std::byte* const target = FindOnly(Patterns::FRAME_START_TARGET, module);
   return start && target && FollowOffset(start + Patterns::FRAME_START_CALL + 1) == target ? start + Patterns::FRAME_START_CALL : nullptr;
}

// ---- What runs in the place of the replaced calls ----

struct Hooks
{
   using Frame = void (*)(void* textures);
   using Scale = void (*)();
   using Taa = void (*)(std::byte* frame_data, std::byte* modes);
   using Downsample = void (*)(std::byte* arguments);

   // The engine's
   Frame frame = nullptr;
   Scale scale = nullptr;
   Taa taa = nullptr;
   Downsample downsample = nullptr;
   float* current_scale = nullptr;
   const std::byte* is_scale_frozen = nullptr;
   // Luma's, on the main thread before it reads its frame counter for the jitter
   void (*on_frame)() = nullptr;
};

inline Hooks hooks;

// Luma's scale in place of the one that the engine made of its variables. An x of 0: the engine's.
inline struct
{
   std::atomic<float2> asked = float2{}; // From the main thread
   std::atomic<float2> drawn = float2{}; // What the render thread's current frame has
   std::atomic<float2> last_drawn = float2{}; // The one before it: the engine lets its main thread read the scale before it writes the next one
} luma_scale;

static_assert(std::atomic<float2>::is_always_lock_free);

// The scene's detail, for the output's size in place of the scene's
inline struct
{
   // The engine's
   void (*resize)() = nullptr;
   std::byte* const* output = nullptr;
   const uint2* window = nullptr;
   // Luma's
   std::atomic<int32_t*> water_half_width = nullptr; // "r_waterHalfRes"
   std::atomic<bool> has_full_water = false; // Asked for by the main thread
   float* model_half = nullptr; // In place of the engine's 0.5, near its code
} detail;

// The water and its reflections have half the output's width with "r_waterHalfRes", times the scale. A scaled scene gets them without it. The engine makes
// images again only when it finds another size of the output, and then only those whose own size changed.
inline void OnResize()
{
   static std::optional<int32_t> own; // While Luma's stands in for it
   int32_t* const half_width = detail.water_half_width;
   std::byte* const output = *detail.output;
   const uint2 window = *detail.window;
   const bool is_full = detail.has_full_water;
   if (!half_width || !output || window.x == 0 || window.y == 0 || is_full == own.has_value()) // Minimized it makes none
      return detail.resize();
   const int32_t last = *half_width;
   *half_width = is_full ? 0 : *own;
   own = is_full ? std::optional(last) : std::nullopt;
   if (*half_width != last)
   {
      // Still close to the size: other threads may read it
      uint32_t width;
      std::memcpy(&width, output + FRAMEBUFFER_WIDTH, sizeof(width));
      width ^= 1;
      std::memcpy(output + FRAMEBUFFER_WIDTH, &width, sizeof(width));
   }
   detail.resize();
}

// Models lose detail where the view's width times a half, of the scene here, is too small for their distance: of the output with this
inline float GetModelHalf(float2 fraction)
{
   return fraction.x > 0.f ? 0.5f / fraction.x : 0.5f;
}

// While no other thread runs the code. False with nothing changed.
inline bool InstallDetail(const Detail& found)
{
   using Luma::System::Memory::PatchMemory;
   auto* const model_half = static_cast<float*>(Luma::System::Memory::VirtualAllocNear(found.model_offset, sizeof(float), PAGE_READWRITE));
   if (!model_half)
      return false;
   *model_half = GetModelHalf({});
   const ptrdiff_t distance = reinterpret_cast<std::byte*>(model_half) - (found.model_offset + sizeof(int32_t));
   if (distance != int32_t(distance))
      return false;
   detail.resize = reinterpret_cast<void (*)()>(FollowOffset(found.resize_call + 1));
   detail.output = found.output;
   detail.window = found.window;
   int32_t engine_offset;
   std::memcpy(&engine_offset, found.model_offset, sizeof(engine_offset));
   const auto offset = int32_t(distance);
   if (!PatchMemory(found.model_offset, &offset, sizeof(offset)))
      return false;
   if (!Luma::System::Memory::RedirectCall(found.resize_call, reinterpret_cast<void*>(&OnResize)))
   {
      PatchMemory(found.model_offset, &engine_offset, sizeof(engine_offset));
      return false;
   }
   detail.model_half = model_half;
   return true;
}

// What the engine reads in place of "r_shadingRate", whose number stays the player's: the game's video settings show it and save it with any other setting
inline struct
{
   const int32_t* own = nullptr;
   int32_t* number = nullptr; // Near the engine's code. Null: ScaleControl writes the variable.
   bool is_off = false; // On the main thread, for its next frame
} shading_rate;

// While no other thread runs the code. False with nothing changed.
inline bool InstallShadingRate(const ShadingRate& found)
{
   using Luma::System::Memory::PatchMemory;
   auto* const number = static_cast<int32_t*>(Luma::System::Memory::VirtualAllocNear(found.offsets[0], sizeof(int32_t), PAGE_READWRITE));
   if (!number)
      return false;
   *number = *found.own;
   std::array<int32_t, 3> vanilla = {};
   for (size_t i = 0; i < vanilla.size(); i++)
   {
      const ptrdiff_t distance = reinterpret_cast<std::byte*>(number) - (found.offsets[i] + sizeof(int32_t));
      const auto offset = int32_t(distance);
      if (offset == distance)
      {
         std::memcpy(&vanilla[i], found.offsets[i], sizeof(int32_t));
         if (PatchMemory(found.offsets[i], &offset, sizeof(offset)))
            continue;
      }
      while (i-- > 0)
         PatchMemory(found.offsets[i], &vanilla[i], sizeof(int32_t));
      return false;
   }
   shading_rate = {.own = found.own, .number = number};
   return true;
}

// From Hooks::on_frame, before ScaleControl: takes the shading rate out of its variables where the engine reads Luma's number
inline void TakeShadingRate(WantedCVars* wanted)
{
   if (shading_rate.number)
      shading_rate.is_off = std::exchange((*wanted)[size_t(CVar::ShadingRate)], std::nullopt).has_value();
}

// The scale that the engine has for the frame is Luma's
inline bool IsLumaScale(const float4& resolution_scale)
{
   const auto is_drawn = [&resolution_scale](float2 drawn) { return drawn.x > 0.f && IsFraction(resolution_scale, drawn); };
   return is_drawn(luma_scale.drawn) || is_drawn(luma_scale.last_drawn);
}

// Of the thread that records the post process, while it does
struct PostProcess
{
   bool can_upscale = false; // Inside the TAA's call, and what follows it is recorded on this thread after it
   std::optional<uint32_t> phase; // The jitter's, from the byte that the engine's own weights come from
   bool upscaled = false; // Luma's image fills the output: from the TAA to the tonemap
};

inline thread_local PostProcess post_process;

inline void OnFrame(void* textures)
{
   if (hooks.on_frame)
      hooks.on_frame();
   if (shading_rate.number)
      std::atomic_ref(*shading_rate.number).store(shading_rate.is_off ? 0 : *shading_rate.own, std::memory_order_relaxed);
   hooks.frame(textures);
}

inline void OnScale()
{
   hooks.scale();
   // The engine keeps the scale in some of its modes: Luma's too then
   if (*hooks.is_scale_frozen != std::byte(0))
      return;
   const float2 asked = luma_scale.asked;
   if (asked.x > 0.f)
   {
      hooks.current_scale[0] = asked.x;
      hooks.current_scale[1] = asked.y;
   }
   luma_scale.last_drawn = luma_scale.drawn.load();
   luma_scale.drawn = asked;
   if (detail.model_half)
      std::atomic_ref(*detail.model_half).store(GetModelHalf(asked), std::memory_order_relaxed);
}

inline void OnTaa(std::byte* frame_data, std::byte* modes)
{
   post_process = {.can_upscale = frame_data[FrameData::ASYNCHRONOUS] == std::byte(0)};
   const std::byte *own_modes, *view;
   std::memcpy(&own_modes, frame_data + FrameData::MODES, sizeof(own_modes));
   std::memcpy(&view, frame_data + FrameData::VIEW, sizeof(view));
   int32_t mode;
   std::memcpy(&mode, own_modes + FrameData::ANTI_ALIASING, sizeof(mode));
   if (view && mode >= TSSAA && mode <= LAST_TSSAA)
      post_process.phase = uint32_t(view[FrameData::VIEW_PHASE]);
   hooks.taa(frame_data, modes);
   post_process.can_upscale = false;
   // What draws after the TAA takes its size from here: the flares, the motion blur, the tonemap
   constexpr float2 FULL = {1.f, 1.f};
   if (post_process.upscaled)
      std::memcpy(frame_data + FrameData::FRACTION, &FULL, sizeof(FULL));
}

inline void OnDownsample(std::byte* arguments)
{
   if (post_process.upscaled)
      arguments[SOURCE_SCALED] = arguments[TARGET_SCALED] = std::byte(0);
   hooks.downsample(arguments);
}

// While no other thread runs the calls. All or none.
inline bool Install(const Engine& engine, void (*on_frame)())
{
   using Luma::System::Memory::PatchMemory;
   using Luma::System::Memory::RedirectCall;

   struct Change
   {
      std::byte* site = nullptr;
      void* destination = nullptr;
      std::array<std::byte, 4> offset = {};
   };

   const auto follow = [](std::byte* call) { return FollowOffset(call + 1); };
   hooks = {.frame = reinterpret_cast<Hooks::Frame>(follow(engine.frame_call)),
      .scale = reinterpret_cast<Hooks::Scale>(follow(engine.scale_call)),
      .taa = reinterpret_cast<Hooks::Taa>(follow(engine.taa_call)),
      .downsample = reinterpret_cast<Hooks::Downsample>(follow(engine.downsample_calls[0])),
      .current_scale = engine.scale,
      .is_scale_frozen = engine.is_scale_frozen,
      .on_frame = on_frame};
   std::array<Change, 6> changes = {{{engine.taa_call, reinterpret_cast<void*>(&OnTaa)},
      {engine.downsample_calls[0], reinterpret_cast<void*>(&OnDownsample)},
      {engine.downsample_calls[1], reinterpret_cast<void*>(&OnDownsample)},
      {engine.downsample_calls[2], reinterpret_cast<void*>(&OnDownsample)},
      {engine.scale_call, reinterpret_cast<void*>(&OnScale)},
      {engine.frame_call, reinterpret_cast<void*>(&OnFrame)}}};
   for (size_t i = 0; i < changes.size(); i++)
   {
      std::memcpy(changes[i].offset.data(), changes[i].site + 1, changes[i].offset.size());
      if (RedirectCall(changes[i].site, changes[i].destination))
         continue;
      while (i-- > 0)
         PatchMemory(changes[i].site + 1, changes[i].offset.data(), changes[i].offset.size());
      return false;
   }
   return true;
}

// Apart from the others: it works without Render Scale, and that without it
inline struct
{
   void (*engine)() = nullptr;
   void (*luma)() = nullptr;
} frame_start;

inline void OnFrameStart()
{
   frame_start.engine();
   frame_start.luma();
}

// While no other thread runs the call
inline bool InstallFrameStart(std::byte* call, void (*on_frame_start)())
{
   frame_start = {.engine = reinterpret_cast<void (*)()>(FollowOffset(call + 1)), .luma = on_frame_start};
   return Luma::System::Memory::RedirectCall(call, reinterpret_cast<void*>(&OnFrameStart)) != nullptr;
}

// On the main thread, which is the one that runs it
inline bool SetJitterPhases(const Engine& engine, uint32_t phases)
{
   const std::byte mask{uint8_t(phases - 1)};
   return *engine.phase_mask == mask || Luma::System::Memory::PatchMemory(engine.phase_mask, &mask, sizeof(mask));
}

// ---- Console variables, on the main thread ----

class CVars
{
public:
   // By their names. False if one is missing.
   bool Find(const Engine& engine)
   {
      constexpr std::array<std::string_view, FOUND_COUNT> NAMES = {
         "r_asyncPostProcess", "r_shadingRate", "vt_lodBias", "vt_feedbackLodBias", "r_lightScatteringQualityResClamp", "r_queryThreshold", "r_decalPixelThresholdFadeStart", "r_decalPixelThresholdFadeEnd", "r_antialiasing", "r_clusteredDeferredRendering", "r_TAASafeMode", "rs_enable", "rs_forceFractionX", "r_waterHalfRes"};
      constexpr size_t NAME = 0x48, NEXT = 0x88;
      set = engine.set_cvar;
      found = {};
      size_t left = found.size();
      const auto read = [](const std::byte* from) {
         const std::byte* pointer;
         std::memcpy(&pointer, from, sizeof(pointer));
         return pointer;
      };
      for (const std::byte* cvar = *engine.cvars; cvar && left > 0; cvar = read(cvar + NEXT))
      {
         const auto* name = reinterpret_cast<const char*>(read(cvar + NAME));
         if (!name)
            continue;
         for (size_t i = 0; i < NAMES.size(); i++)
         {
            if (name != NAMES[i] || found[i])
               continue;
            found[i] = const_cast<std::byte*>(cvar);
            left--;
         }
      }
      return left == 0;
   }

   float Get(CVar cvar) const
   {
      const std::byte* object = found[size_t(cvar)];
      return IsInteger(cvar) ? float(Read<int32_t>(object, INTEGER)) : Read<float>(object, FLOAT);
   }

   void Set(CVar cvar, float value) const
   {
      std::byte* object = found[size_t(cvar)];
      // The engine only reads the number of these. Their text, which the game saves, stays the player's.
      if (cvar != CVar::VtBias && cvar != CVar::VtFeedbackBias)
      {
         const auto integer = int32_t(value);
         std::memcpy(object + INTEGER, &integer, sizeof(integer));
         std::memcpy(object + FLOAT, &value, sizeof(value));
         return;
      }
      set(object, std::format("{:.9g}", value).c_str(), true);
   }

   // Whether the game's settings have the frames that Luma can upscale
   bool CanUpscale() const
   {
      const auto get = [this](size_t extra) { return Read<int32_t>(found[CVAR_COUNT + extra], INTEGER); };
      return get(0) == TSSAA && get(1) == 0 && get(2) == 0;
   }

   // Resolution Scale in the game's video settings: off, Adaptive or a fraction
   bool IsAdaptive() const
   {
      const auto fraction = Read<float>(found[CVAR_COUNT + 4], FLOAT);
      return Read<int32_t>(found[CVAR_COUNT + 3], INTEGER) != 0 && !(fraction > 0.f && fraction <= 1.f);
   }

   // "r_waterHalfRes", for OnResize. Not one of CVar: only the render thread may write it, together with the water's images.
   int32_t* GetWaterHalfWidth() const { return reinterpret_cast<int32_t*>(found[CVAR_COUNT + 5] + INTEGER); }

private:
   static constexpr size_t INTEGER = 0x30, FLOAT = 0x34;
   static constexpr size_t FOUND_COUNT = CVAR_COUNT + 6; // By CVar, then what Luma doesn't write here

   static constexpr bool IsInteger(CVar cvar) { return cvar == CVar::AsyncPostProcess || cvar == CVar::ShadingRate || cvar == CVar::LightVolumeWidth || cvar == CVar::QueryThreshold; }

   template <typename Value>
   static Value Read(const std::byte* object, size_t offset)
   {
      Value value;
      std::memcpy(&value, object + offset, sizeof(value));
      return value;
   }

   std::array<std::byte*, FOUND_COUNT> found = {};
   Engine::SetCVar set = nullptr;
};
} // namespace Wolfenstein2
