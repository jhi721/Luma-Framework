#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <vector>

#include "Common/Math.hpp"
#include "System/MemoryScan.hpp"

// The engine's functions that Luma's upscalers stand in front of
namespace DoomEternal {
// Which of the 32 levels of the resolution scale, from 1 down, every image may have. On each frame: 0 and FLT_MAX, any, or NVIDIA DLSS's own.
using SetScaleLimits = void (*)(void* scale, float minimum, float maximum);
// NVSDK_NGX_VULKAN_Init, of the NGX library in the executable. `info` is null: only the DLSS next to the executable is found.
using StartNgx = int32_t (*)(uint64_t application, const wchar_t* data_path, void* instance, void* physical_device, void* device, const void* info, int32_t version);
// Those that write the scene's base size, from which the engine makes all of its images again when it changed
using WriteBaseSize = void (*)();
// Output / base width, for the depth of field and the decals. Always 1 without the game's own DLSS.
using GetBaseRatio = float (*)(void* render_system);
// Makes the samplers of the scene's textures again when their mip bias changed. On each frame, from one place and without a lock.
using UpdateSamplers = void (*)(void* samplers, const void* view);
// Whether an image doesn't have the size that it should, for which the engine then waits for the GPU. On each frame, before the resize of all of them, which
// leaves those of the right size alone. Both sizes are a width and a height.
using CompareImages = bool (*)(const int32_t* base, const int32_t* output);
// The same for the images of one render target
using CompareTarget = bool (*)(void* target, int32_t width, int32_t height, int32_t depth);
using ResizeTarget = void (*)(void* target, int32_t width, int32_t height, int32_t depth);

namespace Patterns {
using Luma::System::Memory::ANY;
using Luma::System::Memory::BytePattern;
// clang-format off
// The whole function
constexpr std::array<BytePattern, 118> SET_SCALE_LIMITS = {{
   0x0F, 0x57, 0xDB, 0x48, 0x8D, 0x05, ANY, ANY, ANY, ANY, 0xF3, 0x0F, 0x10, 0xD9, 0x0F, 0x57, 0xE4, 0x0F, 0x57, 0xC9, 0x4C, 0x8B, 0xC1, 0xF3, 0x0F, 0x10, 0xCA, 0x0F,
   0x28, 0xD3, 0xF3, 0x0F, 0x5D, 0xD1, 0xF3, 0x0F, 0x5F, 0xD9, 0x0F, 0x2F, 0xD4, 0x72, 0x26, 0xBA, 0x1F, 0x00, 0x00, 0x00, 0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0xF3,
   0x0F, 0x10, 0x01, 0x0F, 0x2F, 0xC2, 0x73, 0x0D, 0xFF, 0xCA, 0x48, 0x83, 0xE9, 0x04, 0x48, 0x3B, 0xC8, 0x7D, 0xEC, 0xEB, 0x04, 0x41, 0x89, 0x50, 0x10, 0x0F, 0x2F, 0xDC,
   0x72, 0x1F, 0x33, 0xC9, 0x48, 0x8D, 0x15, ANY, ANY, ANY, ANY, 0x90, 0x0F, 0x2F, 0x18, 0x73, 0x0C, 0xFF, 0xC1, 0x48, 0x83, 0xC0, 0x04, 0x48, 0x3B, 0xC2, 0x7C, 0xF0,
   0xC3, 0x41, 0x89, 0x48, 0x14, 0xC3
}};
// From its first byte to the check of the first call's result
constexpr std::array<BytePattern, 89> START_NGX = {{
   0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18, 0x56, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x40, 0x4C, 0x8B, 0xA4, 0x24, 0x90,
   0x00, 0x00, 0x00, 0x49, 0x8B, 0xF1, 0x44, 0x8B, 0xBC, 0x24, 0xA0, 0x00, 0x00, 0x00, 0x49, 0x8B, 0xE8, 0x48, 0x8B, 0x9C, 0x24, 0x98, 0x00, 0x00, 0x00, 0x4C, 0x8B, 0xF2,
   0x4C, 0x8B, 0xE9, 0x44, 0x89, 0x7C, 0x24, 0x28, 0x4D, 0x8B, 0xCC, 0x48, 0x89, 0x5C, 0x24, 0x20, 0x4C, 0x8B, 0xC6, 0x48, 0x8B, 0xD5, 0x49, 0x8B, 0xCE, 0xE8, ANY, ANY,
   ANY, ANY, 0x83, 0xF8, 0x01
}};
// The whole function
constexpr std::array<BytePattern, 135> UPDATE_BASE_SIZE = {{
   0x48, 0x83, 0xEC, 0x28, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x01, 0x75, 0x16, 0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x83, 0x78, 0x08, 0x02, 0x0F, 0x94, 0xC0, 0x88,
   0x05, ANY, ANY, ANY, ANY, 0xEB, 0x07, 0x0F, 0xB6, 0x05, ANY, ANY, ANY, ANY, 0x3C, 0x01, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x75, 0x3C, 0x89, 0x44, 0x24, 0x30,
   0x48, 0x8D, 0x15, ANY, ANY, ANY, ANY, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x8D, 0x4C, 0x24, 0x30, 0x89, 0x44, 0x24, 0x34, 0xE8, ANY, ANY, ANY, ANY, 0x8B,
   0x05, ANY, ANY, ANY, ANY, 0x89, 0x05, ANY, ANY, ANY, ANY, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x89, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x83, 0xC4, 0x28, 0xC3,
   0x89, 0x05, ANY, ANY, ANY, ANY, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x89, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x83, 0xC4, 0x28, 0xC3
}};
// Up to its call of the one above
constexpr std::array<BytePattern, 27> REFRESH_BASE_SIZE = {{
   0x48, 0x83, 0xEC, 0x28, 0xB2, 0x01, 0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0x84, 0xC0, 0x74, 0x15, 0xE8, ANY, ANY, ANY, ANY
}};
// Its start
constexpr std::array<BytePattern, 19> CHANGE_MODE = {{
   0x40, 0x55, 0x48, 0x8B, 0xEC, 0x48, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00, 0xB2, 0x01, 0x48, 0x89, 0x5C, 0x24, 0x78
}};
// Up to its check of the second byte
constexpr std::array<BytePattern, 29> GET_BASE_RATIO = {{
   0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x3D, ANY, ANY, ANY, ANY, 0x00, 0x48, 0x8B, 0xD9, 0x74, 0x45, 0x80, 0x3D, ANY, ANY, ANY, ANY,
   0x00
}};
// From its first byte to its read of r_dlssTextureLodBias
constexpr std::array<BytePattern, 257> UPDATE_SAMPLERS = {{
   0x48, 0x8B, 0xC4, 0x48, 0x89, 0x58, 0x08, 0x48, 0x89, 0x70, 0x10, 0x48, 0x89, 0x78, 0x18, 0x4C, 0x89, 0x68, 0x20, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x68, 0xA1,
   0x48, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00, 0xF3, 0x0F, 0x10, 0x05, ANY, ANY, ANY, ANY, 0xBE, 0x06, 0x00, 0x00, 0x00, 0x0F, 0x29, 0x70, 0xD8, 0x41, 0xBD, 0x04, 0x00,
   0x00, 0x00, 0x0F, 0x29, 0x78, 0xC8, 0x4C, 0x8B, 0xFA, 0x44, 0x0F, 0x29, 0x40, 0xB8, 0x48, 0x8B, 0xF9, 0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x0F, 0x57, 0xFF, 0xF3,
   0x44, 0x0F, 0x10, 0x05, ANY, ANY, ANY, ANY, 0x44, 0x8B, 0x70, 0x08, 0x41, 0x83, 0xFE, 0x03, 0x8B, 0xC6, 0xF3, 0x0F, 0x11, 0x45, 0x8B, 0x41, 0x0F, 0x44, 0xC5, 0x48,
   0xC7, 0x44, 0x24, 0x24, 0x00, 0x00, 0x00, 0x00, 0x89, 0x44, 0x24, 0x20, 0xC7, 0x45, 0x87, 0x00, 0x00, 0x00, 0x00, 0x66, 0xC7, 0x45, 0x93, 0x00, 0x00, 0x75, 0x06, 0x41,
   0x0F, 0x28, 0xC0, 0xEB, 0x0C, 0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0xF3, 0x0F, 0x10, 0x40, 0x0C, 0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0xF3, 0x0F, 0x11, 0x45,
   0x8F, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0x8B, 0xD8, 0xE8, ANY, ANY, ANY, ANY, 0x0F, 0xAF, 0xD8, 0x48, 0x8D, 0x0D, ANY, ANY,
   ANY, ANY, 0x66, 0x0F, 0x6E, 0xF3, 0x0F, 0x5B, 0xF6, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x8D, 0x0D, ANY, ANY, ANY, ANY, 0x8B, 0xD8, 0xE8, ANY, ANY, ANY, ANY,
   0x0F, 0xAF, 0xD8, 0x66, 0x0F, 0x6E, 0xC3, 0x0F, 0x5B, 0xC0, 0xF3, 0x0F, 0x5E, 0xF0, 0x44, 0x0F, 0x2F, 0xC6, 0x76, 0x0F, 0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0xF3,
   0x44, 0x0F, 0x10, 0x40, 0x0C
}};
// Its start, up to the read of its first global
constexpr std::array<BytePattern, 66> COMPARE_IMAGES = {{
   0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0xAC, 0x24, 0x90, 0xFE, 0xFF, 0xFF, 0x48, 0x81, 0xEC, 0x70,
   0x02, 0x00, 0x00, 0x0F, 0x29, 0xB4, 0x24, 0x60, 0x02, 0x00, 0x00, 0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x85, 0x50, 0x01, 0x00, 0x00,
   0x44, 0x8B, 0x31, 0x4C, 0x8D, 0x3D, ANY, ANY, ANY, ANY
}};
// Its start
constexpr std::array<BytePattern, 16> RESIZE_IMAGES = {{
   0x4C, 0x8B, 0xDC, 0x55, 0x56, 0x41, 0x56, 0x41, 0x57, 0x49, 0x8D, 0xAB, 0x28, 0xFE, 0xFF, 0xFF
}};
// Its start
constexpr std::array<BytePattern, 44> RESIZE_TARGET = {{
   0x40, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xF8, 0x48, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05,
   ANY, ANY, ANY, ANY, 0x48, 0x33, 0xC4, 0x48, 0x89, 0x45, 0xF0, 0xBE, 0x01, 0x00, 0x00, 0x00
}};
// Its start
constexpr std::array<BytePattern, 34> COMPARE_TARGET = {{
   0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x6C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x57, 0x41, 0x56, 0x41, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x41, 0x8B, 0xF1, 0x48,
   0x8D, 0x79, 0x10, 0x41, 0x8B, 0xE8
}};
// idCommonLocal::Frame after its own limiter (0x43D830): mov [?], eax; call; mov rbx, rax; lea rcx, [rbp - ?]; sub rbx, r?; call
constexpr std::array<BytePattern, 22> FRAME_START = {{
   0x89, 0x05, ANY, ANY, ANY, ANY, 0xE8, ANY, ANY, ANY, ANY, 0x48, 0x8B, 0xD8, 0x48, 0x8D, 0x4D, ANY, 0x49, 0x2B, ANY, 0xE8
}};
// The start of what it calls (0x3E9EA0)
constexpr std::array<BytePattern, 33> FRAME_START_TARGET = {{
   0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x15, ANY, ANY, ANY, ANY, 0x48, 0x85, 0xD2, 0x75, 0x28, 0x48, 0x8B, 0x0D, ANY, ANY, ANY, ANY, 0x48, 0xB8, 0xDB, 0x34, 0xB6,
   0xD7, 0x82, 0xDE, 0x1B, 0x43
}};
// clang-format on
} // namespace Patterns

// Null in a build with other code
template <typename Function>
Function FindFunction(std::span<const Luma::System::Memory::BytePattern> pattern, HMODULE module = nullptr)
{
   const std::vector<std::byte*> found = Luma::System::Memory::ScanModuleForPattern(pattern, module);
   return found.size() == 1 ? reinterpret_cast<Function>(found[0]) : nullptr;
}

// The least scale for the engine, which has 100% as its only level then. NVIDIA DLSS's limits stay.
constexpr float GetMinimumScale(float minimum, float maximum, bool holds_full_size)
{
   const bool is_free = minimum == 0.f && maximum == std::numeric_limits<float>::max();
   return holds_full_size && is_free ? 1.f : minimum;
}

inline constexpr float MIN_RENDER_SCALE = 0.5f;

constexpr Luma::Math::uint2 GetBaseSize(Luma::Math::uint2 output, float scale)
{
   const auto get = [scale](uint32_t size) { return scale < 1.f ? std::max(uint32_t(float(size) * scale + 0.5f), 1u) : size; };
   return {get(output.x), get(output.y)};
}

struct RenderScaleState
{
   bool is_available = false; // All of the engine's functions are known and hooked
   bool is_enabled = false; // Luma itself
   bool is_upscaling = false;
   bool has_taa = false; // The last scene had the game's TAA, which the upscaler replaces
   bool is_held = false; // At 100%, as the upscaler kept failing below it (RenderScaleHold)
};

// 1: the game's full size
constexpr float GetWantedScale(float setting, const RenderScaleState& state)
{
   return state.is_available && state.is_enabled && state.is_upscaling && state.has_taa && !state.is_held ? setting : 1.f;
}

struct RenderScaleCode
{
   WriteBaseSize update = nullptr; // UpdateDlssSettings (0x1CBFA60): the output's size, or what the game's own DLSS wants
   WriteBaseSize refresh = nullptr; // The same under the engine's lock (0x1CBEF80)
   WriteBaseSize change_mode = nullptr; // Writes it by itself (0x1CC04D0)
   GetBaseRatio get_ratio = nullptr; // 0x1CBF920
   std::array<int32_t*, 2> base = {}; // Width and height
   std::array<int32_t*, 2> output = {};
   uint8_t* is_dlss_active = nullptr; // The game's own
};

// Relative to the next instruction. `immediate`: the bytes in between.
template <typename Value>
Value* GetOperand(std::byte* function, size_t offset, size_t immediate = 0)
{
   int32_t distance;
   std::memcpy(&distance, function + offset, sizeof(distance));
   return reinterpret_cast<Value*>(function + offset + sizeof(distance) + immediate + distance);
}

inline bool IsVariable(const void* address)
{
   MEMORY_BASIC_INFORMATION region;
   return VirtualQuery(address, &region, sizeof(region)) != 0 && region.State == MEM_COMMIT && (region.Protect & (PAGE_READWRITE | PAGE_WRITECOPY)) != 0;
}

// None unless all of it is as expected
inline std::optional<RenderScaleCode> FindRenderScaleCode(HMODULE module = nullptr)
{
   auto* const update = FindFunction<std::byte*>(Patterns::UPDATE_BASE_SIZE, module);
   auto* const refresh = FindFunction<std::byte*>(Patterns::REFRESH_BASE_SIZE, module);
   auto* const change_mode = FindFunction<std::byte*>(Patterns::CHANGE_MODE, module);
   auto* const get_ratio = FindFunction<std::byte*>(Patterns::GET_BASE_RATIO, module);
   if (!update || !refresh || !change_mode || !get_ratio)
      return std::nullopt;
   const RenderScaleCode code = {
      .update = reinterpret_cast<WriteBaseSize>(update),
      .refresh = reinterpret_cast<WriteBaseSize>(refresh),
      .change_mode = reinterpret_cast<WriteBaseSize>(change_mode),
      .get_ratio = reinterpret_cast<GetBaseRatio>(get_ratio),
      .base = {GetOperand<int32_t>(update, 0x72), GetOperand<int32_t>(update, 0x7E)},
      .output = {GetOperand<int32_t>(update, 0x2E), GetOperand<int32_t>(update, 0x78)},
      .is_dlss_active = GetOperand<uint8_t>(update, 0x1D),
   };
   // The function names each of them twice, but the output's width
   const bool is_consistent = GetOperand<int32_t>(update, 0x5B) == code.base[0] && GetOperand<int32_t>(update, 0x67) == code.base[1] && GetOperand<int32_t>(update, 0x41) == code.output[1] &&
      GetOperand<uint8_t>(update, 0x26) == code.is_dlss_active && GetOperand<uint8_t>(get_ratio, 0x18, 1) == code.is_dlss_active && GetOperand<std::byte>(refresh, 0x17) == update;
   const std::array<const void*, 5> variables = {code.base[0], code.base[1], code.output[0], code.output[1], code.is_dlss_active};
   for (size_t i = 0; i < variables.size(); i++)
   {
      if (!IsVariable(variables[i]) || std::ranges::count(variables, variables[i]) != 1)
         return std::nullopt;
   }
   return is_consistent ? std::optional(code) : std::nullopt;
}

// Luma's scale of the engine's base size. Any thread: the engine's own are the readers.
class RenderScale
{
public:
   // Once, before the hooks
   void Use(const RenderScaleCode& found)
   {
      code = found;
   }

   // Whether it's another one: the engine has to write its size again then ("refresh")
   bool Ask(float scale)
   {
      return asked.exchange(scale) != scale;
   }

   float GetAsked() const
   {
      return asked;
   }

   // After each of the engine's functions that wrote the base size. The game's own DLSS keeps its size.
   void Apply() const
   {
      const float scale = asked;
      if (scale >= 1.f || !IsLumas())
         return;
      const Luma::Math::uint2 size = GetBaseSize(Read(code.output), scale);
      std::atomic_ref(*code.base[0]).store(int32_t(size.x));
      std::atomic_ref(*code.base[1]).store(int32_t(size.y));
   }

   // None at the full size, and with the game's own DLSS, whose ratio the engine knows
   std::optional<float> GetRatio() const
   {
      if (!IsLumas())
         return std::nullopt;
      const Luma::Math::uint2 base = Read(code.base), output = Read(code.output);
      return base == output || base.x == 0 ? std::nullopt : std::optional(float(output.x) / float(base.x));
   }

   // Whether a scene smaller than the output is Luma's doing
   bool IsLumas() const
   {
      return code.is_dlss_active && std::atomic_ref(*code.is_dlss_active).load() != 1;
   }

private:
   static Luma::Math::uint2 Read(const std::array<int32_t*, 2>& size)
   {
      return {uint32_t(std::atomic_ref(*size[0]).load()), uint32_t(std::atomic_ref(*size[1]).load())};
   }

   RenderScaleCode code;
   std::atomic<float> asked = 1.f;
};

struct LodBiasCode
{
   UpdateSamplers update = nullptr; // 0x1D0AFA0
   std::byte* const* variable = nullptr; // r_dlssTextureLodBias, null until the engine registered it
};

inline std::optional<LodBiasCode> FindLodBiasCode(HMODULE module = nullptr)
{
   auto* const update = FindFunction<std::byte*>(Patterns::UPDATE_SAMPLERS, module);
   if (!update)
      return std::nullopt;
   auto* const variable = GetOperand<std::byte*>(update, 0xF7);
   if (reinterpret_cast<uintptr_t>(variable) % alignof(std::byte*) != 0 || !IsVariable(variable))
      return std::nullopt;
   return LodBiasCode{.update = reinterpret_cast<UpdateSamplers>(update), .variable = variable};
}

// Null unless it's a number that can be written
inline float* GetLodBias(std::byte* const* variable)
{
   auto* const value = reinterpret_cast<float*>(reinterpret_cast<uintptr_t>(*variable) + 0xC);
   return reinterpret_cast<uintptr_t>(value) % alignof(float) == 0 && IsVariable(value) && std::isfinite(*value) ? value : nullptr;
}

// The engine's bias is log2 of the areas' ratio, so 2 * log2(scale), plus r_dlssTextureLodBias below 100% and -1 at 100% alone. This makes it log2(scale) - 1
// at every scale. `ratio`: RenderScale::GetRatio.
inline float GetLodBiasOffset(std::optional<float> ratio)
{
   return ratio ? std::log2(*ratio) - 1.f : 0.f;
}

// Runs `update` with the offset on top of the player's value, which is back after it, unless the console wrote another one meanwhile
template <typename Function>
void RunWithOffset(float* value, float offset, Function update)
{
   const std::atomic_ref<float> variable(*value);
   const float players = variable.fetch_add(offset);
   update();
   float lumas = players + offset;
   variable.compare_exchange_strong(lumas, players);
}

// The render targets that the engine fills from the upscaled scene, but sizes by the base size
struct BloomCode
{
   static constexpr uint32_t LEVEL_TARGETS = 3;
   static constexpr uint32_t PYRAMID_TARGETS = 6 * LEVEL_TARGETS;
   static constexpr uint32_t SHARED_TARGETS = 3;
   static constexpr uint32_t REFRACTION_TARGETS = 4;
   static constexpr uint32_t REFRACTION_OFFSET = 0x5F0;

   CompareImages compare_images = nullptr; // 0x1CD9D20
   CompareTarget compare_target = nullptr; // 0x1C74900
   ResizeTarget resize_target = nullptr; // 0x1C743C0
   // The engine's pointers, null until it has made the targets
   void* const* pyramid = nullptr; // Of the bloom and the refraction's blur, from half the size down
   void* const* shared = nullptr; // Others with the images of the pyramid's levels 2 to 4
   void* const* lens_flares = nullptr;
   std::byte* const* refraction = nullptr; // What has the refraction's history, at the pixels of the pyramid's level 0
};

// None unless all of it is as expected
inline std::optional<BloomCode> FindBloomCode(HMODULE module = nullptr)
{
   auto* const compare_images = FindFunction<std::byte*>(Patterns::COMPARE_IMAGES, module);
   auto* const resize_images = FindFunction<std::byte*>(Patterns::RESIZE_IMAGES, module);
   auto* const compare_target = FindFunction<std::byte*>(Patterns::COMPARE_TARGET, module);
   auto* const resize_target = FindFunction<std::byte*>(Patterns::RESIZE_TARGET, module);
   if (!compare_images || !resize_images || !compare_target || !resize_target)
      return std::nullopt;
   const BloomCode code = {
      .compare_images = reinterpret_cast<CompareImages>(compare_images),
      .compare_target = reinterpret_cast<CompareTarget>(compare_target),
      .resize_target = reinterpret_cast<ResizeTarget>(resize_target),
      .pyramid = GetOperand<void*>(resize_images, 0x2CD),
      .shared = GetOperand<void*>(resize_images, 0x53A),
      .lens_flares = GetOperand<void*>(resize_images, 0xDD2),
      .refraction = GetOperand<std::byte*>(resize_images, 0x334),
   };
   // Both functions name the same targets, and call the two of a target for them
   const auto is_operand = [](std::byte* function, size_t offset, const void* expected) { return GetOperand<void>(function, offset) == expected; };
   const auto* const pyramid_end = code.pyramid + BloomCode::PYRAMID_TARGETS;
   const auto* const shared_end = code.shared + BloomCode::SHARED_TARGETS;
   const bool is_consistent = is_operand(compare_images, 0x321, code.pyramid) && is_operand(compare_images, 0x32C, pyramid_end) && is_operand(resize_images, 0x2D8, pyramid_end) &&
      is_operand(compare_images, 0x404, code.shared) && is_operand(compare_images, 0x447, shared_end) && is_operand(resize_images, 0x579, shared_end) && is_operand(compare_images, 0xAC6, code.lens_flares) &&
      std::memcmp(resize_images + 0x33A, &BloomCode::REFRACTION_OFFSET, sizeof(uint32_t)) == 0 && is_operand(compare_images, 0x371, compare_target) && is_operand(compare_images, 0xAEF, compare_target) &&
      std::ranges::all_of(std::array{0x30D, 0x388, 0x596, 0xE0C}, [&](size_t offset) { return is_operand(resize_images, offset, resize_target); });
   const std::array<const void*, 4> variables = {code.pyramid, code.shared, code.lens_flares, code.refraction};
   const bool are_variables = std::ranges::all_of(variables, [](const void* variable) { return reinterpret_cast<uintptr_t>(variable) % alignof(void*) == 0 && IsVariable(variable); });
   return is_consistent && are_variables ? std::optional(code) : std::nullopt;
}

// How often the target's size is half of the screen's. None for one that isn't listed.
inline std::optional<uint32_t> GetBloomShift(const BloomCode& code, const void* target)
{
   if (!target)
      return std::nullopt;
   for (uint32_t i = 0; i < BloomCode::PYRAMID_TARGETS; i++)
   {
      if (code.pyramid[i] == target)
         return 1 + i / BloomCode::LEVEL_TARGETS;
   }
   for (uint32_t i = 0; i < BloomCode::SHARED_TARGETS; i++)
   {
      if (code.shared[i] == target)
         return 3 + i;
   }
   if (*code.lens_flares == target)
      return 2;
   for (uint32_t i = 0; *code.refraction && i < BloomCode::REFRACTION_TARGETS; i++)
   {
      if (reinterpret_cast<void* const*>(*code.refraction + BloomCode::REFRACTION_OFFSET)[i] == target)
         return 1;
   }
   return std::nullopt;
}

// Sizes these targets by the output below 100%. One decision per frame, as an image that is compared with one size and resized to another is made again on
// every frame.
class BloomSize
{
public:
   // Once, before the hooks
   void Use(const BloomCode& found)
   {
      code = found;
   }

   // Before the engine compares its images. Nothing is Luma's with the game's own DLSS.
   void Begin(const RenderScale& scale, const int32_t* output)
   {
      size = scale.GetRatio() ? Luma::Math::uint2{uint32_t(output[0]), uint32_t(output[1])} : Luma::Math::uint2{};
   }

   // None if the engine's own size stays
   std::optional<Luma::Math::uint2> GetSize(const void* target) const
   {
      const Luma::Math::uint2 output = size;
      const std::optional<uint32_t> shift = output.x != 0 ? GetBloomShift(code, target) : std::nullopt;
      return shift ? std::optional(Luma::Math::uint2{std::max(output.x >> *shift, 1u), std::max(output.y >> *shift, 1u)}) : std::nullopt;
   }

   // Of the pyramid's level 0, 0 if it's the engine's own
   uint32_t GetWidth() const
   {
      return size.load().x >> 1;
   }

private:
   BloomCode code;
   std::atomic<Luma::Math::uint2> size; // The output's, 0 if the engine's own sizes stay
};

// The call (E8) on the main thread once per frame, after the engine's own frame rate limit and before the jobs that read the input. Null in a build with
// other code.
inline std::byte* FindFrameStart(HMODULE module = nullptr)
{
   constexpr size_t CALL = 6;
   auto* const start = FindFunction<std::byte*>(Patterns::FRAME_START, module);
   auto* const target = FindFunction<std::byte*>(Patterns::FRAME_START_TARGET, module);
   return start && target && GetOperand<std::byte>(start, CALL + 1) == target ? start + CALL : nullptr;
}

inline struct
{
   uint64_t (*engine)() = nullptr; // The time in microseconds
   void (*luma)() = nullptr;
} frame_start;

// Luma's first: the engine counts the time up to here as its sleep
inline uint64_t OnFrameStart()
{
   frame_start.luma();
   return frame_start.engine();
}

// While no other thread runs the call
inline bool InstallFrameStart(std::byte* call, void (*on_frame_start)())
{
   frame_start = {.engine = reinterpret_cast<uint64_t (*)()>(GetOperand<std::byte>(call, 1)), .luma = on_frame_start};
   return Luma::System::Memory::RedirectCall(call, reinterpret_cast<void*>(&OnFrameStart)) != nullptr;
}
} // namespace DoomEternal
