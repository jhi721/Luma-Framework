#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ResolutionScale.hpp"
#include "System/MemoryScan.hpp"

// The engine's code that a scaled scene needs changed, by its bytes in the executable. All of it is found and checked before anything is written.
namespace Doom {
struct Engine
{
   using SetCVar = void (*)(void* cvar, const char* value, bool force);

   // Calls (E8) to replace
   std::byte* frame_call = nullptr; // In the main thread's frame, after the render thread is done with the last one
   std::byte* taa_call = nullptr; // Of the post process, on the thread that records it
   std::array<std::byte*, 3> downsample_calls = {}; // The ones after the TAA. A fourth is before it.
   std::byte* phase_mask = nullptr; // Of the frame counter, for the jitter: the byte after `frame_call` that the same thread runs next

   const std::byte* const* cvars = nullptr; // The first of a list
   SetCVar set_cvar = nullptr;
};

constexpr std::byte VANILLA_PHASE_MASK{7};
constexpr int32_t TSSAA = 6; // "r_antialiasing"

namespace Patterns {
using Luma::System::Memory::ANY;
using Luma::System::Memory::BytePattern;
// clang-format off
// lea rcx, [?]; call; inc dword [rbx + 0x10]; cmp dword [rdi + 8], 0; jle; cmp [r_antialiasing], 6; jl; movzx ecx, byte [rbx + 0x10];
// mov rax, [rdi]; and cl, 7; mov [rax + 0x852], cl
constexpr std::array<BytePattern, 46> FRAME = {{
   0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0xFF, 0x43, 0x10, 0x83, 0x7F, 0x08, 0x00, 0x7E, 0x19, 0x83, 0x3D, ANY, ANY, ANY, ANY, 0x06, 0x7C, 0x10,
   0x0F, 0xB6, 0x4B, 0x10, 0x48, 0x8B, 0x07, 0x80, 0xE1, 0x07, 0x88, 0x88, 0x52, 0x08, 0x00, 0x00
}};
constexpr size_t FRAME_CALL = 7, FRAME_PHASE_MASK = 39;
// What it calls
constexpr std::array<BytePattern, 36> FRAME_TARGET = {{
   0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x63, 0x81, 0x70, 0x0B, 0x02, 0x00, 0x48, 0x8B, 0xD9, 0x8B, 0xB9, 0xEC,
   0x0B, 0x02, 0x00, 0x48, 0x83, 0xF0, 0x01, 0x83
}};
// cmp [r_TAASafeMode], 0; jne; mov rdx, rsi; mov rcx, rbx; call; cmp byte [rsi + 0x17], 0
constexpr std::array<BytePattern, 24> TAA = {{
   0x83, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x75, 0x0B, 0x48, 0x8B, 0xD6, 0x48, 0x8B, 0xCB, 0xE8, ANY, ANY, ANY, ANY, 0x80, 0x7E, 0x17, 0x00
}};
constexpr size_t TAA_CALL = 15;
constexpr std::array<BytePattern, 38> TAA_TARGET = {{
   0x4C, 0x8B, 0xDC, 0x49, 0x89, 0x5B, 0x10, 0x49, 0x89, 0x73, 0x18, 0x49, 0x89, 0x7B, 0x20, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x49, 0x8D, 0xAB, 0xD8,
   0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x00, 0x02, 0x00, 0x00
}};
// The first downsample. Its arguments 5 and 6: source and target are scaled.
constexpr std::array<BytePattern, 55> DOWNSAMPLE = {{
   0x4C, 0x8B, 0x8B, 0xA0, 0x00, 0x00, 0x00, 0x48, 0x8B, 0xCD, 0x4C, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0x93, 0xE0, 0x01, 0x00, 0x00, 0x40, 0x88, 0x7C, 0x24, 0x48,
   0xC6, 0x44, 0x24, 0x40, 0x00, 0xC6, 0x44, 0x24, 0x38, 0x00, 0xC6, 0x44, 0x24, 0x30, 0x00, 0xC6, 0x44, 0x24, 0x28, 0x01, 0xC6, 0x44, 0x24, 0x20, 0x01, 0xE8
}};
// The exposure's
constexpr std::array<BytePattern, 35> EXPOSURE_DOWNSAMPLE = {{
   0x44, 0x88, 0x7C, 0x24, 0x48, 0x4D, 0x8B, 0x49, 0x30, 0xC6, 0x44, 0x24, 0x40, 0x00, 0xC6, 0x44, 0x24, 0x38, 0x01, 0xC6, 0x44, 0x24, 0x30, 0x01, 0xC6, 0x44, 0x24, 0x28,
   0x00, 0xC6, 0x44, 0x24, 0x20, 0x01, 0xE8
}};
// The bloom's
constexpr std::array<BytePattern, 32> BLOOM_DOWNSAMPLE = {{
   0xC6, 0x44, 0x24, 0x38, 0x00, 0xC6, 0x44, 0x24, 0x30, 0x00, 0x4C, 0x8D, 0x0C, 0x5B, 0xC6, 0x44, 0x24, 0x28, 0x00, 0x4E, 0x8B, 0x8C, 0xCF, 0x98, 0x00, 0x00, 0x00, 0x88,
   0x44, 0x24, 0x20, 0xE8
}};
constexpr std::array<BytePattern, 37> DOWNSAMPLE_TARGET = {{
   0x48, 0x8B, 0xC4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x68, 0xC1, 0x48, 0x81, 0xEC, 0xC0, 0x00, 0x00, 0x00, 0x0F, 0x29, 0x70, 0xB8,
   0x0F, 0x29, 0x78, 0xA8, 0x44, 0x0F, 0x29, 0x40, 0x98
}};
// idCVar's registration: mov rax, [list]; mov [rsi + 0x90], rax; mov [list], rsi
constexpr std::array<BytePattern, 21> CVAR_LIST = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x89, 0x86, 0x90, 0x00, 0x00, 0x00, 0x48, 0x89, 0x35, ANY, ANY, ANY, ANY
}};
constexpr std::array<BytePattern, 26> SET_CVAR = {{
   0x40, 0x55, 0x56, 0x57, 0xB8, 0x70, 0x40, 0x00, 0x00, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x2B, 0xE0, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF
}};
// The virtual textures' pages of a frame: the loop that adds the locked ones to the ones that the feedback asks for, to the end of the code that is
// replaced. eax = [rbx + 0x209B8]; the source is [rbx + rax * 8 + 0x209C0], the target the same of 0x209A0 and 0x209A8: a count, and pages from 0x30 on.
constexpr std::array<BytePattern, 112> LOCKED_PAGES = {{
   0x8B, 0x83, 0xB8, 0x09, 0x02, 0x00, 0x44, 0x8B, 0xCF, 0x48, 0x8B, 0x8C, 0xC3, 0xC0, 0x09, 0x02, 0x00, 0x48, 0x39, 0x39, 0x76, 0x5A, 0x45, 0x8B, 0xC6, 0x8B, 0x83, 0xA0,
   0x09, 0x02, 0x00, 0x4D, 0x8D, 0x40, 0x08, 0x41, 0xFF, 0xC1, 0x48, 0x8B, 0x94, 0xC3, 0xA8, 0x09, 0x02, 0x00, 0x8B, 0x83, 0xB8, 0x09, 0x02, 0x00, 0x48, 0x8B, 0x0A, 0x48,
   0x8B, 0x84, 0xC3, 0xC0, 0x09, 0x02, 0x00, 0x49, 0x8B, 0x44, 0x00, 0xF8, 0x48, 0x89, 0x44, 0xCA, 0x30, 0x8B, 0x83, 0xA0, 0x09, 0x02, 0x00, 0x48, 0x8B, 0x8C, 0xC3, 0xA8,
   0x09, 0x02, 0x00, 0x48, 0xFF, 0x01, 0x8B, 0x83, 0xB8, 0x09, 0x02, 0x00, 0x48, 0x8B, 0x8C, 0xC3, 0xC0, 0x09, 0x02, 0x00, 0x49, 0x63, 0xC1, 0x48, 0x3B, 0x01, 0x72, 0xA9
}};
// The main thread's loop: cmp [com_syncToTime], r15d; setne dl; movss xmm2, [rdi + 0x1234]; movss xmm0, [?]; call; mov [?], rax; mov edx, [?]
constexpr std::array<BytePattern, 44> FRAME_START = {{
   0x44, 0x39, 0x3D, ANY, ANY, ANY, ANY, 0x0F, 0x95, 0xC2, 0xF3, 0x0F, 0x10, 0x97, 0x34, 0x12, 0x00, 0x00, 0xF3, 0x0F, 0x10, 0x05, ANY, ANY, ANY, ANY, 0xE8, ANY,
   ANY, ANY, ANY, 0x48, 0x89, 0x05, ANY, ANY, ANY, ANY, 0x8B, 0x15, ANY, ANY, ANY, ANY
}};
constexpr size_t FRAME_START_CALL = 26;
// What it calls, the engine's frame rate limit
constexpr std::array<BytePattern, 39> FRAME_START_TARGET = {{
   0x40, 0x57, 0x48, 0x83, 0xEC, 0x60, 0x48, 0xC7, 0x44, 0x24, 0x20, 0xFE, 0xFF, 0xFF, 0xFF, 0x48, 0x89, 0x5C, 0x24, 0x70, 0x0F, 0x29, 0x74, 0x24, 0x50, 0x0F, 0x29, 0x7C,
   0x24, 0x40, 0x0F, 0x28, 0xF2, 0x0F, 0x28, 0xF8, 0x0F, 0x2F, 0x3D
}};
// Where a view gets the scale: movss xmm6, [1.0]; ...; movss [rsi + 0x15E0], xmm7; lea r8, [rsp + 0x20]; movss [rsi + 0x15E4], xmm8; movaps xmm0, xmm6
constexpr std::array<BytePattern, 85> VIEW_SCALE = {{
   0xF3, 0x0F, 0x10, 0x35, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0x15, ANY, ANY, ANY, ANY, 0x0F, 0x28, 0xC6, 0x0F, 0x28, 0xCE, 0xF3, 0x0F, 0x11, 0x7C, 0x24, 0x20, 0xF3,
   0x0F, 0x5E, 0xC7, 0xF3, 0x41, 0x0F, 0x5E, 0xC8, 0xF3, 0x0F, 0x11, 0x44, 0x24, 0x28, 0xF3, 0x0F, 0x11, 0x4C, 0x24, 0x2C, 0xF3, 0x44, 0x0F, 0x11, 0x44, 0x24, 0x24, 0xE8,
   ANY, ANY, ANY, ANY, 0xF3, 0x0F, 0x11, 0xBE, 0xE0, 0x15, 0x00, 0x00, 0x4C, 0x8D, 0x44, 0x24, 0x20, 0xF3, 0x44, 0x0F, 0x11, 0x86, 0xE4, 0x15, 0x00, 0x00, 0x0F, 0x28,
   0xC6
}};
constexpr size_t VIEW_SCALE_STORES = 60;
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

// Whether the TAA's own code has the offsets of the post process's data that "OnTaa" reads
inline bool ReadsFrameData(const std::byte* post_process_taa_call, const std::byte* taa)
{
   struct Instruction
   {
      const std::byte* at = nullptr;
      std::string_view bytes;
   };

   using namespace std::string_view_literals;
   const Instruction instructions[] = {
      {post_process_taa_call - 0x8B, "\x0F\xB6\x7B\x08"sv}, // movzx edi, byte [rbx + 8]: asynchronous
      {taa + 0xCC, "\xF3\x0F\x59\x87\xC0\x01\x00\x00"sv}, // mulss xmm0, [rdi + 0x1C0]: the fraction
      {taa + 0xF2, "\xF3\x0F\x59\x87\xC4\x01\x00\x00"sv},
      {taa + 0x132, "\x8B\x83\xA4\x00\x00\x00"sv}, // mov eax, [rbx + 0xA4]: the anti-aliasing mode
      {taa + 0x180, "\x48\x8B\x47\x28"sv}, // mov rax, [rdi + 0x28]: the view
      {taa + 0x19F, "\x44\x0F\xB6\x80\x32\x08\x00\x00"sv}, // movzx r8d, byte [rax + 0x832]: its jitter phase
   };
   for (const Instruction& instruction : instructions)
   {
      if (std::memcmp(instruction.at, instruction.bytes.data(), instruction.bytes.size()) != 0)
         return false;
   }
   return true;
}

// Why not, in a build with other code
inline std::expected<Engine, std::string_view> FindEngine(HMODULE module = nullptr)
{
   const auto find = [module](std::span<const Patterns::BytePattern> pattern) { return FindOnly(pattern, module); };
   std::byte* const frame = find(Patterns::FRAME);
   std::byte* const frame_target = find(Patterns::FRAME_TARGET);
   if (!frame || !frame_target || FollowOffset(frame + Patterns::FRAME_CALL + 1) != frame_target)
      return std::unexpected("the frame");
   std::byte* const taa = find(Patterns::TAA);
   std::byte* const taa_target = find(Patterns::TAA_TARGET);
   if (!taa || !taa_target || FollowOffset(taa + Patterns::TAA_CALL + 1) != taa_target || !ReadsFrameData(taa + Patterns::TAA_CALL, taa_target))
      return std::unexpected("the TAA");
   std::byte* const downsample = find(Patterns::DOWNSAMPLE_TARGET);
   Engine engine = {.frame_call = frame + Patterns::FRAME_CALL, .taa_call = taa + Patterns::TAA_CALL, .phase_mask = frame + Patterns::FRAME_PHASE_MASK};
   const std::array<std::span<const Patterns::BytePattern>, 3> callers = {Patterns::DOWNSAMPLE, Patterns::EXPOSURE_DOWNSAMPLE, Patterns::BLOOM_DOWNSAMPLE};
   for (size_t i = 0; i < callers.size(); i++)
   {
      std::byte* const caller = find(callers[i]);
      engine.downsample_calls[i] = caller ? caller + callers[i].size() - 1 : nullptr;
      if (!caller || !downsample || FollowOffset(engine.downsample_calls[i] + 1) != downsample)
         return std::unexpected("the downsample");
   }
   std::byte* const list = find(Patterns::CVAR_LIST);
   std::byte* const set_cvar = find(Patterns::SET_CVAR);
   if (!list || !set_cvar || FollowOffset(list + 3) != FollowOffset(list + 17))
      return std::unexpected("the console variables");
   engine.cvars = reinterpret_cast<const std::byte* const*>(FollowOffset(list + 3));
   engine.set_cvar = reinterpret_cast<Engine::SetCVar>(set_cvar);
   return engine;
}

// The call of the engine's own frame rate limit in the main thread's loop, the last thing before it reads the input. Null in a build with other code.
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
   using Taa = void (*)(std::byte* frame_data, std::byte* view);
   using Downsample = void (*)(void* commands, void* unknown, void* source, void* target, bool source_scaled, bool target_scaled, bool, bool, bool, bool);

   // The engine's
   Frame frame = nullptr;
   Taa taa = nullptr;
   Downsample downsample = nullptr;
   // Luma's, on the main thread before it reads its frame counter for the jitter
   void (*on_frame)() = nullptr;
};

inline Hooks hooks;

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
   hooks.frame(textures);
}

inline void OnTaa(std::byte* frame_data, std::byte* view)
{
   constexpr size_t ASYNCHRONOUS = 0x8, VIEW = 0x28, FRACTION = 0x1C0, VIEW_PHASE = 0x832, ANTI_ALIASING = 0xA4;
   post_process = {.can_upscale = frame_data[ASYNCHRONOUS] == std::byte(0)};
   int32_t mode;
   std::memcpy(&mode, view + ANTI_ALIASING, sizeof(mode));
   if (mode >= TSSAA && mode <= 9) // As the engine's own code
   {
      const std::byte* frame_view;
      std::memcpy(&frame_view, frame_data + VIEW, sizeof(frame_view));
      post_process.phase = uint32_t(frame_view[VIEW_PHASE]);
   }
   hooks.taa(frame_data, view);
   post_process.can_upscale = false;
   // Made for each frame. What draws after the TAA takes its size from here.
   constexpr float2 FULL = {1.f, 1.f};
   if (post_process.upscaled)
      std::memcpy(frame_data + FRACTION, &FULL, sizeof(FULL));
}

inline void OnDownsample(void* commands, void* unknown, void* source, void* target, bool source_scaled, bool target_scaled, bool a, bool b, bool c, bool d)
{
   const bool full = post_process.upscaled;
   hooks.downsample(commands, unknown, source, target, source_scaled && !full, target_scaled && !full, a, b, c, d);
}

// Apart from the others: it works without Render Scale, and that without it
inline struct
{
   uint64_t (*engine)(float time_scale, bool sync, float ms) = nullptr; // Returns the microseconds that it waited
   void (*luma)() = nullptr;
} frame_start;

inline uint64_t OnFrameStart(float time_scale, bool sync, float ms)
{
   const uint64_t waited = frame_start.engine(time_scale, sync, ms);
   frame_start.luma();
   return waited;
}

// While no other thread runs the call
inline bool InstallFrameStart(std::byte* call, void (*on_frame_start)())
{
   frame_start = {.engine = reinterpret_cast<uint64_t (*)(float, bool, float)>(FollowOffset(call + 1)), .luma = on_frame_start};
   return Luma::System::Memory::RedirectCall(call, reinterpret_cast<void*>(&OnFrameStart)) != nullptr;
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
      .taa = reinterpret_cast<Hooks::Taa>(follow(engine.taa_call)),
      .downsample = reinterpret_cast<Hooks::Downsample>(follow(engine.downsample_calls[0])),
      .on_frame = on_frame};
   std::array<Change, 5> changes = {{{engine.taa_call, reinterpret_cast<void*>(&OnTaa)},
      {engine.downsample_calls[0], reinterpret_cast<void*>(&OnDownsample)},
      {engine.downsample_calls[1], reinterpret_cast<void*>(&OnDownsample)},
      {engine.downsample_calls[2], reinterpret_cast<void*>(&OnDownsample)},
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

// Both page lists have room for 8192 pages. The feedback stops there, the locked pages that the engine adds after it don't and write over the heap:
// 5692 + 3058 of them at 4K. The same loop with the check, the pages that don't fit are left out. Before the engine's own code runs.
inline bool LimitLockedPages(HMODULE module = nullptr)
{
   // clang-format off
   constexpr uint8_t LIMITED[] = {
      0x8B, 0x83, 0xB8, 0x09, 0x02, 0x00, // mov eax, [rbx + 0x209B8]
      0x48, 0x8B, 0x8C, 0xC3, 0xC0, 0x09, 0x02, 0x00, // mov rcx, [rbx + rax * 8 + 0x209C0]
      0x8B, 0x83, 0xA0, 0x09, 0x02, 0x00, // mov eax, [rbx + 0x209A0]
      0x48, 0x8B, 0x94, 0xC3, 0xA8, 0x09, 0x02, 0x00, // mov rdx, [rbx + rax * 8 + 0x209A8]
      0x4C, 0x8B, 0x02, // mov r8, [rdx]
      0x45, 0x33, 0xC9, // xor r9d, r9d
      0x4C, 0x3B, 0x09, // next: cmp r9, [rcx]
      0x73, 0x1B, // jae done
      0x49, 0x81, 0xF8, 0x00, 0x20, 0x00, 0x00, // cmp r8, 8192
      0x73, 0x12, // jae done
      0x4A, 0x8B, 0x44, 0xC9, 0x30, // mov rax, [rcx + r9 * 8 + 0x30]
      0x4A, 0x89, 0x44, 0xC2, 0x30, // mov [rdx + r8 * 8 + 0x30], rax
      0x49, 0xFF, 0xC1, // inc r9
      0x49, 0xFF, 0xC0, // inc r8
      0xEB, 0xE0, // jmp next
      0x4C, 0x89, 0x02, // done: mov [rdx], r8
      0xEB, 0x29, // jmp over what is left of the vanilla loop
   };
   // clang-format on
   static_assert(sizeof(LIMITED) + 0x29 == Patterns::LOCKED_PAGES.size());
   std::byte* const site = FindOnly(Patterns::LOCKED_PAGES, module);
   return site && Luma::System::Memory::PatchMemory(site, LIMITED, sizeof(LIMITED));
}

// A lens flare's visibility is its query's samples over its area in pixels. For that the engine multiplies the view's size by the scale, but the size is
// already scaled: at 50% the area is a quarter of the drawn one, and a flare that is a quarter visible is at its full strength. Nothing else reads the
// view's scale, so it becomes 1. A fault of the game's own Resolution Scale too. Before the engine's own code runs.
inline bool FixFlareVisibility(HMODULE module = nullptr)
{
   // clang-format off
   constexpr uint8_t STORES[] = {
      0xF3, 0x0F, 0x11, 0xB6, 0xE0, 0x15, 0x00, 0x00, // movss [rsi + 0x15E0], xmm6
      0x4C, 0x8D, 0x44, 0x24, 0x20, // lea r8, [rsp + 0x20]
      0xF3, 0x40, 0x0F, 0x11, 0xB6, 0xE4, 0x15, 0x00, 0x00, // movss [rsi + 0x15E4], xmm6, with a prefix for the vanilla length
   };
   // clang-format on
   std::byte* const site = FindOnly(Patterns::VIEW_SCALE, module);
   if (!site)
      return false;
   float one;
   std::memcpy(&one, FollowOffset(site + 4), sizeof(one));
   return one == 1.f && Luma::System::Memory::PatchMemory(site + Patterns::VIEW_SCALE_STORES, STORES, sizeof(STORES));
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
      constexpr std::array<std::string_view, CVAR_COUNT + 1> NAMES = {
         "rs_enable", "rs_forceFractionX", "rs_forceFractionY", "r_taaNegativeLodBiasVT", "vt_lodBias", "vt_feedbackLodBias", "r_asyncPostProcess", "r_queryThreshold", "r_antialiasing"};
      constexpr size_t NAME = 0x50, NEXT = 0x90;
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

   void Set(CVar cvar, float value) const { set(found[size_t(cvar)], std::format("{:.9g}", value).c_str(), true); }

   int32_t GetAntiAliasing() const { return Read<int32_t>(found[CVAR_COUNT], INTEGER); }

private:
   static constexpr size_t INTEGER = 0x30, FLOAT = 0x34;

   static constexpr bool IsInteger(CVar cvar) { return cvar == CVar::ScaleEnable || cvar == CVar::NegativeVtBias || cvar == CVar::AsyncPostProcess || cvar == CVar::QueryThreshold; }

   template <typename Value>
   static Value Read(const std::byte* object, size_t offset)
   {
      Value value;
      std::memcpy(&value, object + offset, sizeof(value));
      return value;
   }

   std::array<std::byte*, CVAR_COUNT + 1> found = {}; // By CVar, then the anti-aliasing mode, which Luma only reads
   Engine::SetCVar set = nullptr;
};
} // namespace Doom
