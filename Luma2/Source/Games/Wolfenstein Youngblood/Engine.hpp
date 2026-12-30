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
namespace Youngblood {
struct Engine
{
   using SetCVar = bool (*)(void* cvar, const char* value, bool force);

   // Calls (E8) to replace
   std::byte* frame_call = nullptr; // In the main thread's frame, after the render thread is done with the last one
   std::byte* taa_call = nullptr; // Of the post process, on the thread that records it
   std::array<std::byte*, 3> downsample_calls = {}; // The ones after the TAA that read a scaled image
   std::byte* gpu_time_call = nullptr; // For each view of the world, before its culling, with the last known frame's GPU time
   std::byte* phase_mask = nullptr; // Of the frame counter, for the jitter: after `frame_call`, on the same thread

   // The render thread ends its frame with SetEvent for the main one, right before it makes the next frame's scale from its variables' numbers
   std::byte* event_offset = nullptr; // Of that call, to the import
   std::array<std::byte*, 4> scale_offsets = {}; // Of the only instructions that read "rs_enable", "rs_headRoomMode", "rs_forceFractionX" and Y for the scale
   const float* scale = nullptr; // Current X and Y
   const std::byte* is_scale_frozen = nullptr;
   const std::byte* is_scale_full = nullptr; // The engine draws the frame at 100%, whatever the variables have
   uint64_t* gpu_time = nullptr; // Of the last frame that is known, in microseconds. 0 without a view of the world.
   const std::byte* const* cvars = nullptr; // The first of a list
   SetCVar set_cvar = nullptr;
};

constexpr std::byte VANILLA_PHASE_MASK{7};
constexpr int32_t TSSAA = 6, LAST_TSSAA = 9; // "r_antialiasing"

namespace Patterns {
using Luma::System::Memory::ANY;
using Luma::System::Memory::BytePattern;
// clang-format off
// call; mov edx, [rbx + 0x1C]; inc edx
constexpr std::array<BytePattern, 10> FRAME = {{0xE8, ANY, ANY, ANY, ANY, 0x8B, 0x53, 0x1C, 0xFF, 0xC2}};
constexpr std::array<BytePattern, 17> FRAME_TARGET = {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x63, 0x05, ANY, ANY, ANY, ANY}};
// call; lea rcx, [rdi + 0x1560]
constexpr std::array<BytePattern, 12> FRAME_START = {{0xE8, ANY, ANY, ANY, ANY, 0x48, 0x8D, 0x8F, 0x60, 0x15, 0x00, 0x00}};
constexpr std::array<BytePattern, 14> FRAME_START_TARGET = {{0x48, 0x8B, 0xC4, 0x48, 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00, 0x48, 0x89, 0x58, 0xF8}};
// movzx ecx, byte [rbx + 0x1C]; and cl, 7; mov rax, [rsi]; mov [rax + 0x2E2], cl
constexpr std::array<BytePattern, 16> PHASE = {{0x0F, 0xB6, 0x4B, 0x1C, 0x80, 0xE1, 0x07, 0x48, 0x8B, 0x06, 0x88, 0x88, 0xE2, 0x02, 0x00, 0x00}};
constexpr size_t PHASE_MASK = 6;
// call [SetEvent]; cmp byte [frozen], 0; jne; cmp byte [full], 0; movss xmm0, [scale]
constexpr std::array<BytePattern, 30> SCALE = {{
   0xFF, 0x15, ANY, ANY, ANY, ANY, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x85, ANY, ANY, ANY, ANY, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0xF3, 0x0F, 0x10, 0x05
}};
constexpr size_t SCALE_EVENT = 2, SCALE_FROZEN = 8, SCALE_FULL = 21, SCALE_CURRENT = 30;
// mov rdx, rax; mov r9, r15; mov r8, rbx; mov rcx, rsi; call; mov rcx, r15; call
constexpr std::array<BytePattern, 21> GPU_TIME = {{0x48, 0x8B, 0xD0, 0x4D, 0x8B, 0xCF, 0x4C, 0x8B, 0xC3, 0x48, 0x8B, 0xCE, 0xE8, ANY, ANY, ANY, ANY, 0x49, 0x8B, 0xCF, 0xE8}};
constexpr size_t GPU_TIME_CALL = 12;
constexpr std::array<BytePattern, 28> GPU_TIME_TARGET = {{
   0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x0F, 0x29, 0x74, 0x24, 0x40, 0x49, 0x8B, 0xF9
}};
// mov rdx, r13; mov rcx, rbx; call; test byte [r13 + 0x2E], 0x10
constexpr std::array<BytePattern, 16> TAA = {{0x49, 0x8B, 0xD5, 0x48, 0x8B, 0xCB, 0xE8, ANY, ANY, ANY, ANY, 0x41, 0xF6, 0x45, 0x2E, 0x10}};
constexpr size_t TAA_CALL = 6;
constexpr std::array<BytePattern, 22> TAA_TARGET = {{
   0x48, 0x8B, 0xC4, 0x53, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00
}};
constexpr std::array<BytePattern, 26> TAA_CONSTANTS = {{
   0x48, 0x8B, 0xC4, 0x48, 0x89, 0x50, 0x10, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xA8, 0x28, 0xFF, 0xFF, 0xFF
}};
// The post process's, the exposure's first one and the bloom's, from their call
constexpr std::array<BytePattern, 12> DOWNSAMPLE = {{0xE8, ANY, ANY, ANY, ANY, 0x44, 0x0F, 0xB6, 0xC6, 0x48, 0x8B, 0xCB}};
constexpr std::array<BytePattern, 10> EXPOSURE_DOWNSAMPLE = {{0xE8, ANY, ANY, ANY, ANY, 0xBF, 0x28, 0x00, 0x00, 0x00}};
constexpr std::array<BytePattern, 11> BLOOM_DOWNSAMPLE = {{0xE8, ANY, ANY, ANY, ANY, 0xFF, 0xC6, 0x48, 0x83, 0xFB, 0x05}};
constexpr std::array<BytePattern, 16> DOWNSAMPLE_TARGET = {{0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x20, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56}};
// mov rbx, [list]; mov edi, edx; test rbx, rbx
constexpr std::array<BytePattern, 22> CVAR_LIST = {{0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x1D, ANY, ANY, ANY, ANY, 0x8B, 0xFA, 0x48, 0x85, 0xDB}};
constexpr size_t CVAR_LIST_OFFSET = 13;
constexpr std::array<BytePattern, 51> SET_CVAR = {{
   0x40, 0x57, 0xB8, 0x60, 0x40, 0x00, 0x00, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x2B, 0xE0, 0x48, 0xC7, 0x44, 0x24, 0x50, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x9C, 0x24, 0x70, 0x40, 0x00, 0x00,
   0x48, 0x89, 0xB4, 0x24, 0x78, 0x40, 0x00, 0x00, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x48, 0x8D, 0x35, ANY, ANY
}};
// call; movzx edi, al; call; mov ecx, [?]
constexpr std::array<BytePattern, 15> RESIZE = {{0xE8, ANY, ANY, ANY, ANY, 0x0F, 0xB6, 0xF8, 0xE8, ANY, ANY, ANY, ANY, 0x8B, 0x0D}};
constexpr std::array<BytePattern, 16> RESIZE_TARGET = {{0x48, 0x83, 0xEC, 0x68, 0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x89, 0x5C, 0x24, 0x60}};
// xor r14d, r14d; xor r9d, r9d; cmp [r_shadingRate], r9d; mov rcx, rdi
constexpr std::array<BytePattern, 16> SHADING_RATE_SCENE = {{0x45, 0x33, 0xF6, 0x45, 0x33, 0xC9, 0x44, 0x39, 0x0D, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0xCF}};
constexpr std::array<BytePattern, 16> SHADING_RATE_COMPUTE = {{0x48, 0x8B, 0xC4, 0x48, 0x83, 0xEC, 0x78, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x0F, 0x84}};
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

struct CodePattern
{
   const std::byte* at = nullptr;
   std::string_view bytes;
};

inline bool HasPatterns(std::span<const CodePattern> patterns)
{
   return std::ranges::all_of(patterns, [](const CodePattern& pattern) { return std::memcmp(pattern.at, pattern.bytes.data(), pattern.bytes.size()) == 0; });
}

// The post process's data, made for each frame, and what the TAA gets with it
namespace FrameData {
constexpr size_t ASYNCHRONOUS = 0xC, MODES = 0x20, VIEW = 0x28, FRACTION = 0x1A8;
constexpr size_t ANTI_ALIASING = 0xB0; // Of the modes
constexpr size_t VIEW_PHASE = 0x2B2;
} // namespace FrameData

// A downsample's arguments
constexpr size_t SOURCE_SCALED = 0x28, TARGET_SCALED = 0x29;

// Whether the engine's own code has the offsets above
inline bool ReadsFrameData(const std::byte* taa_call, const std::byte* taa, const std::byte* taa_constants, const std::byte* downsample)
{
   using namespace std::string_view_literals;
   const CodePattern patterns[] = {
      {taa_call - 0x1D3, "\x0F\xB6\x73\x0C"sv}, // movzx esi, byte [rbx + 0xC]
      {taa + 0x78, "\xF3\x0F\x59\x83\xA8\x01\x00\x00"sv}, // mulss xmm0, [rbx + 0x1A8]
      {taa + 0x9F, "\xF3\x0F\x59\x83\xAC\x01\x00\x00"sv},
      {taa_constants + 0x74, "\x4C\x8B\x61\x20"sv}, // mov r12, [rcx + 0x20]
      {taa_constants + 0xBD, "\x49\x8B\x4D\x28"sv}, // mov rcx, [r13 + 0x28]
      {taa_constants + 0xE7, "\x41\x8B\x84\x24\xB0\x00\x00\x00"sv}, // mov eax, [r12 + 0xB0]
      {taa_constants + 0x14F, "\x44\x0F\xB6\x81\xB2\x02\x00\x00"sv}, // movzx r8d, byte [rcx + 0x2B2]
      {downsample + 0x19, "\x80\x79\x28\x00"sv}, // cmp byte [rcx + 0x28], 0
      {downsample + 0x8E, "\x80\x79\x29\x00"sv},
   };
   return HasPatterns(patterns);
}

// Where the scale's update reads its variables, from Patterns::SCALE's place. "rs_headRoomMode"'s instruction ends with an immediate byte.
constexpr std::array<size_t, 4> SCALE_OFFSETS = {0x56, 0x64, 0x1CC, 0x1E6};
constexpr std::array<size_t, 4> SCALE_IMMEDIATES = {0, 1, 0, 0};
constexpr int32_t FIXED_SCALE = 5; // For "rs_enable": 1 to 4 are the engine's adaptive ways, any other but 0 goes straight to the two fractions

inline bool ReadsScale(std::byte* scale)
{
   using namespace std::string_view_literals;
   const CodePattern patterns[] = {
      {scale + 0x22, "\xF3\x0F\x10\x0D"sv}, // movss xmm1, [scale + 4]
      {scale + 0x54, "\x8B\x0D"sv}, // mov ecx, [rs_enable]
      {scale + 0x5A, "\x85\xC9\x0F\x84"sv}, // test ecx, ecx; je
      {scale + 0x62, "\x83\x3D"sv}, // cmp dword [rs_headRoomMode], -1; je
      {scale + 0x68, "\xFF\x0F\x84"sv},
      {scale + 0xB0, "\x83\xE9\x01\x0F\x84"sv}, // sub ecx, 1; je, three times
      {scale + 0xB9, "\x83\xE9\x01\x0F\x84"sv},
      {scale + 0xC2, "\x83\xE9\x01\x0F\x84"sv},
      {scale + 0xCB, "\x83\xF9\x01\x0F\x85"sv}, // cmp ecx, 1; jne
      {scale + 0x1C8, "\xF3\x0F\x10\x05"sv}, // movss xmm0, [rs_forceFractionX]
      {scale + 0x1D0, "\x0F\x2F\xC7\x76\x0D\x0F\x2F\xF0\x72\x08\xF3\x0F\x11\x05"sv}, // Above 0 and up to 1: movss [scale], xmm0
      {scale + 0x1E2, "\xF3\x0F\x10\x05"sv},
      {scale + 0x1EA, "\x0F\x2F\xC7\x76\x0D\x0F\x2F\xF0\x72\x08\xF3\x0F\x11\x05"sv},
   };
   constexpr size_t CURRENT_Y = 0x26, FIXED = 0xD0, FRACTIONS = 0x1C8;
   return HasPatterns(patterns) && FollowOffset(scale + CURRENT_Y) == FollowOffset(scale + Patterns::SCALE_CURRENT) + sizeof(float) && FollowOffset(scale + FIXED) == scale + FRACTIONS;
}

// What of the scene's detail the engine takes from its size. Apart from Engine: the scale works without it.
// Only the water: the engine fades its models and decals by the output's size already.
struct Detail
{
   std::byte* resize_call = nullptr; // On the render thread, before each frame: makes images again whose size changed
   std::byte* const* output = nullptr; // The output's framebuffer
   const uint2* window = nullptr;
};

constexpr size_t FRAMEBUFFER_WIDTH = 4;

inline std::optional<Detail> FindDetail(HMODULE module = nullptr)
{
   using namespace std::string_view_literals;
   std::byte* const resize = FindOnly(Patterns::RESIZE, module);
   std::byte* const target = FindOnly(Patterns::RESIZE_TARGET, module);
   if (!resize || !target || FollowOffset(resize + 1) != target)
      return std::nullopt;
   constexpr size_t WINDOW = 0x57, OUTPUT = 0xC6;
   const CodePattern patterns[] = {
      {target + WINDOW, "\x48\x8B\x0D"sv}, // mov rcx, [window]
      {target + OUTPUT, "\x48\x8B\x05"sv}, // mov rax, [output]
      {target + 0xD4, "\x44\x39\x70\x04\x75\x0A\x44\x39\x78\x08"sv}, // cmp [rax + 4], r14d; jne; cmp [rax + 8], r15d
      {target + 0x7BB, "\x44\x39\x2D"sv}, // cmp [r_waterHalfRes], r13d
   };
   if (!HasPatterns(patterns))
      return std::nullopt;
   return Detail{.resize_call = resize,
      .output = reinterpret_cast<std::byte* const*>(FollowOffset(target + OUTPUT + 3)),
      .window = reinterpret_cast<const uint2*>(FollowOffset(target + WINDOW + 3))};
}

// From the views' call to the next frame, on several threads
inline struct
{
   std::atomic<uint64_t> measured = 0;
   uint64_t last = 0; // For the main thread, from OnFrame on. 0 if no view was drawn since.
} gpu_time;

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
   const ShadingRate found = {.offsets = {scene + 9, compute + 0xC4, compute + 0x1D9}, .own = reinterpret_cast<const int32_t*>(FollowOffset(scene + 9))};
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
   if (!frame || !frame_target || !phase || FollowOffset(frame + 1) != frame_target)
      return std::unexpected("the frame");
   std::byte* const scale = find(Patterns::SCALE);
   if (!scale || !ReadsScale(scale))
      return std::unexpected("the resolution scale");
   std::byte* const gpu_time_place = find(Patterns::GPU_TIME);
   std::byte* const gpu_time_target = find(Patterns::GPU_TIME_TARGET);
   if (!gpu_time_place || !gpu_time_target || FollowOffset(gpu_time_place + Patterns::GPU_TIME_CALL + 1) != gpu_time_target)
      return std::unexpected("the GPU time");
   std::byte* const taa = find(Patterns::TAA);
   std::byte* const taa_target = find(Patterns::TAA_TARGET);
   std::byte* const taa_constants = find(Patterns::TAA_CONSTANTS);
   std::byte* const downsample = find(Patterns::DOWNSAMPLE_TARGET);
   if (!taa || !taa_target || !taa_constants || !downsample || FollowOffset(taa + Patterns::TAA_CALL + 1) != taa_target || !ReadsFrameData(taa + Patterns::TAA_CALL, taa_target, taa_constants, downsample))
      return std::unexpected("the TAA");
   Engine engine = {.frame_call = frame,
      .taa_call = taa + Patterns::TAA_CALL,
      .gpu_time_call = gpu_time_place + Patterns::GPU_TIME_CALL,
      .phase_mask = phase + Patterns::PHASE_MASK,
      .event_offset = scale + Patterns::SCALE_EVENT,
      .scale = reinterpret_cast<const float*>(FollowOffset(scale + Patterns::SCALE_CURRENT)),
      .is_scale_frozen = FollowOffset(scale + Patterns::SCALE_FROZEN) + 1, // An immediate byte follows the offset
      .is_scale_full = FollowOffset(scale + Patterns::SCALE_FULL) + 1,
      .gpu_time = &gpu_time.last};
   std::ranges::transform(SCALE_OFFSETS, engine.scale_offsets.begin(), [scale](size_t offset) { return scale + offset; });
   const std::array<std::span<const Patterns::BytePattern>, 3> callers = {Patterns::DOWNSAMPLE, Patterns::EXPOSURE_DOWNSAMPLE, Patterns::BLOOM_DOWNSAMPLE};
   for (size_t i = 0; i < callers.size(); i++)
   {
      engine.downsample_calls[i] = find(callers[i]);
      if (!engine.downsample_calls[i] || FollowOffset(engine.downsample_calls[i] + 1) != downsample)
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
   return start && target && FollowOffset(start + 1) == target ? start : nullptr;
}

// ---- What runs in the place of the replaced calls ----

struct Hooks
{
   using Frame = void (*)();
   using Taa = void (*)(std::byte* frame_data, std::byte* modes);
   using Downsample = void (*)(std::byte* arguments);
   using GpuTime = void (*)(void* views, void* parameters, uint64_t microseconds, void* view);
   using SignalEvent = BOOL(WINAPI*)(HANDLE event);

   // The engine's
   Frame frame = nullptr;
   Taa taa = nullptr;
   Downsample downsample = nullptr;
   GpuTime gpu_time = nullptr;
   const SignalEvent* signal = nullptr; // Its import
   const int32_t* scale_enabled = nullptr; // Its variables' numbers, the player's
   const int32_t* scale_head_room = nullptr;
   std::array<const float*, 2> scale_fraction = {};
   const std::byte* is_scale_frozen = nullptr;
   const std::byte* is_scale_full = nullptr;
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

// What the engine's scale update reads in place of its variables, near its code. The variables themselves stay the player's: the game's video settings
// show their numbers and save them with any other setting.
struct ScaleNumbers
{
   int32_t enabled = 0;
   int32_t head_room = 0;
   std::array<float, 2> fraction = {};
   Hooks::SignalEvent signal = nullptr; // OnScale
};

inline ScaleNumbers* scale_numbers = nullptr;

static_assert(std::atomic<float2>::is_always_lock_free);

// The scene's detail, for the output's size in place of the scene's
inline struct
{
   // The engine's
   bool (*resize)() = nullptr;
   std::byte* const* output = nullptr;
   const uint2* window = nullptr;
   // Luma's
   std::atomic<int32_t*> water_half_width = nullptr; // "r_waterHalfRes"
   std::atomic<bool> has_full_water = false; // Asked for by the main thread
} detail;

// The water and its reflections have half the output's width with "r_waterHalfRes", times the scale. A scaled scene gets them without it. The engine makes
// images again only when it finds another size of the output, and then only those whose own size changed.
inline bool OnResize()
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
   return detail.resize();
}

// While no other thread runs the code. False with nothing changed.
inline bool InstallDetail(const Detail& found)
{
   detail.resize = reinterpret_cast<bool (*)()>(FollowOffset(found.resize_call + 1));
   detail.output = found.output;
   detail.window = found.window;
   return Luma::System::Memory::RedirectCall(found.resize_call, reinterpret_cast<void*>(&OnResize)) != nullptr;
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

inline void OnFrame()
{
   std::atomic_ref(gpu_time.last).store(gpu_time.measured.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
   if (hooks.on_frame)
      hooks.on_frame();
   if (shading_rate.number)
      std::atomic_ref(*shading_rate.number).store(shading_rate.is_off ? 0 : *shading_rate.own, std::memory_order_relaxed);
   hooks.frame();
}

inline void OnGpuTime(void* views, void* parameters, uint64_t microseconds, void* view)
{
   gpu_time.measured.store(microseconds, std::memory_order_relaxed);
   hooks.gpu_time(views, parameters, microseconds, view);
}

// The player's without Luma's
inline void SetScaleNumbers(float2 fraction)
{
   ScaleNumbers& numbers = *scale_numbers;
   const bool is_luma = fraction.x > 0.f;
   numbers.enabled = is_luma ? FIXED_SCALE : *hooks.scale_enabled;
   numbers.head_room = is_luma ? 0 : *hooks.scale_head_room;
   numbers.fraction[0] = is_luma ? fraction.x : *hooks.scale_fraction[0];
   numbers.fraction[1] = is_luma ? fraction.y : *hooks.scale_fraction[1];
}

// In place of the render thread's SetEvent: the scale's update comes right after it
inline BOOL WINAPI OnScale(HANDLE event)
{
   const float2 asked = luma_scale.asked;
   SetScaleNumbers(asked);
   // The engine keeps the scale in some of its modes: Luma's too then
   if (*hooks.is_scale_frozen == std::byte(0))
   {
      constexpr float2 FULL = {1.f, 1.f};
      luma_scale.last_drawn = luma_scale.drawn.load();
      luma_scale.drawn = asked.x > 0.f && *hooks.is_scale_full != std::byte(0) ? FULL : asked;
   }
   return (*hooks.signal)(event);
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

// While no other thread runs the code. All or none.
inline bool Install(const Engine& engine, void (*on_frame)())
{
   using Luma::System::Memory::PatchMemory;
   using Luma::System::Memory::RedirectCall;

   struct Change
   {
      std::byte* offset = nullptr; // Of 4 bytes, from the end of the instruction
      void* destination = nullptr;
      std::optional<size_t> immediate; // The bytes between the two. None for a call (E8).
      std::array<std::byte, sizeof(int32_t)> vanilla = {};

      bool Apply() const
      {
         if (!immediate)
            return RedirectCall(offset - 1, destination) != nullptr;
         const ptrdiff_t distance = static_cast<std::byte*>(destination) - (offset + sizeof(int32_t) + *immediate);
         const auto near_distance = int32_t(distance);
         return near_distance == distance && PatchMemory(offset, &near_distance, sizeof(near_distance));
      }
   };

   const auto follow = [](std::byte* call) { return FollowOffset(call + 1); };
   const auto get_variable = [&engine](size_t i) { return FollowOffset(engine.scale_offsets[i]) + SCALE_IMMEDIATES[i]; };
   hooks = {.frame = reinterpret_cast<Hooks::Frame>(follow(engine.frame_call)),
      .taa = reinterpret_cast<Hooks::Taa>(follow(engine.taa_call)),
      .downsample = reinterpret_cast<Hooks::Downsample>(follow(engine.downsample_calls[0])),
      .gpu_time = reinterpret_cast<Hooks::GpuTime>(follow(engine.gpu_time_call)),
      .signal = reinterpret_cast<const Hooks::SignalEvent*>(FollowOffset(engine.event_offset)),
      .scale_enabled = reinterpret_cast<const int32_t*>(get_variable(0)),
      .scale_head_room = reinterpret_cast<const int32_t*>(get_variable(1)),
      .scale_fraction = {reinterpret_cast<const float*>(get_variable(2)), reinterpret_cast<const float*>(get_variable(3))},
      .is_scale_frozen = engine.is_scale_frozen,
      .is_scale_full = engine.is_scale_full,
      .on_frame = on_frame};
   // Never freed: the engine's code reads it for as long as it runs, and Core keeps Luma's dll loaded
   scale_numbers = static_cast<ScaleNumbers*>(Luma::System::Memory::VirtualAllocNear(engine.event_offset, sizeof(ScaleNumbers), PAGE_READWRITE));
   if (!scale_numbers)
      return false;
   scale_numbers->signal = &OnScale;
   SetScaleNumbers({});
   std::array<Change, 11> changes = {{{engine.taa_call + 1, reinterpret_cast<void*>(&OnTaa)},
      {engine.downsample_calls[0] + 1, reinterpret_cast<void*>(&OnDownsample)},
      {engine.downsample_calls[1] + 1, reinterpret_cast<void*>(&OnDownsample)},
      {engine.downsample_calls[2] + 1, reinterpret_cast<void*>(&OnDownsample)},
      {engine.gpu_time_call + 1, reinterpret_cast<void*>(&OnGpuTime)},
      {engine.scale_offsets[0], &scale_numbers->enabled, SCALE_IMMEDIATES[0]},
      {engine.scale_offsets[1], &scale_numbers->head_room, SCALE_IMMEDIATES[1]},
      {engine.scale_offsets[2], &scale_numbers->fraction[0], SCALE_IMMEDIATES[2]},
      {engine.scale_offsets[3], &scale_numbers->fraction[1], SCALE_IMMEDIATES[3]},
      {engine.event_offset, &scale_numbers->signal, 0},
      {engine.frame_call + 1, reinterpret_cast<void*>(&OnFrame)}}};
   for (size_t i = 0; i < changes.size(); i++)
   {
      std::memcpy(changes[i].vanilla.data(), changes[i].offset, changes[i].vanilla.size());
      if (changes[i].Apply())
         continue;
      while (i-- > 0)
         PatchMemory(changes[i].offset, changes[i].vanilla.data(), changes[i].vanilla.size());
      return false;
   }
   return true;
}

// Apart from the others: it works without Render Scale, and that without it
inline struct
{
   void (*engine)(void* common) = nullptr;
   void (*luma)() = nullptr;
} frame_start;

inline void OnFrameStart(void* common)
{
   frame_start.engine(common);
   frame_start.luma();
}

// While no other thread runs the call
inline bool InstallFrameStart(std::byte* call, void (*on_frame_start)())
{
   frame_start = {.engine = reinterpret_cast<void (*)(void*)>(FollowOffset(call + 1)), .luma = on_frame_start};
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
         "r_asyncPostProcess", "r_shadingRate", "vt_lodBias", "vt_feedbackLodBias", "r_lightScatteringQualityResClamp", "r_queryThreshold", "rt_glossyReflectionsBlurRadius", "rt_keepLightsOutsideFrustum", "r_antialiasing", "r_clusteredDeferredRendering", "r_TAASafeMode", "rs_enable", "rs_forceFractionX", "r_waterHalfRes"};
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

   static constexpr bool IsInteger(CVar cvar) { return cvar == CVar::AsyncPostProcess || cvar == CVar::ShadingRate || cvar == CVar::LightVolumeWidth || cvar == CVar::QueryThreshold || cvar == CVar::KeepLights; }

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
} // namespace Youngblood
