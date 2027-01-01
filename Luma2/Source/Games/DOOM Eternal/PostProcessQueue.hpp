#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "RayVariables.hpp"

// Keeps the engine's post process, and with it the present, on the graphics queue for frame generation. The engine presents from its compute queue after an
// asynchronous post process, and a single present from a queue without graphics makes Core refuse to generate until the game restarts.
namespace DoomEternal {
// Writes into the backend whether the frame's post process is asynchronous. Before each frame that is drawn, from one place, in whatever draws it: the render
// thread or a job (0x1CBA366, 0x1CD6B71). One call follows another. `kind`: of the frame, 1 to 4, and only 1 can be asynchronous.
using ChoosePostProcessQueue = void (*)(std::byte* backend, int32_t kind);

namespace Patterns {
// clang-format off
// Its start
constexpr std::array<BytePattern, 31> CHOOSE_QUEUE = {{
   0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB6, 0x81, ANY, ANY, 0x00, 0x00, 0x48, 0x8B, 0xD9, 0x88, 0x81, ANY,
   ANY, 0x00, 0x00
}};
// Its read of r_asyncPostProcess (0x1CDE7B0), up to the test for an AMD GPU that the value 1 needs
constexpr std::array<BytePattern, 33> CHOOSE_QUEUE_READ = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0x8B, 0x48, 0x08, 0x83, 0xF9, 0x02, 0x7D, 0x16, 0x83, 0xF9, 0x01, 0x0F, 0x8C, ANY, ANY, ANY, ANY, 0x83, 0x3D, ANY, ANY,
   ANY, ANY, 0x02, 0x0F, 0x85
}};
// The only other read (0x1D0A024): with r_presentFromAsync, the count of the swapchain's images
constexpr std::array<BytePattern, 42> SWAPCHAIN_READ = {{
   0x48, 0x8B, 0x05, ANY, ANY, ANY, ANY, 0xC7, 0x45, 0x80, 0xE8, 0xCD, 0x9A, 0x3B, 0x89, 0x4D, 0xA0, 0x44, 0x39, 0x70, 0x08, 0x7E, 0x16, 0x48, 0x8B, 0x05, ANY, ANY,
   ANY, ANY, 0x44, 0x39, 0x70, 0x08, 0xB8, 0x03, 0x00, 0x00, 0x00, 0x0F, 0x44, 0xC8
}};
// clang-format on
} // namespace Patterns

struct PostProcessQueueCode
{
   ChoosePostProcessQueue choose_queue = nullptr; // To hook: a hold there is right before the read. Only a config or the console that writes in that instant comes in between.
   // r_asyncPostProcess, the engine's pointer to it, null until it has registered the variable. Integer. 0: never, 1: on AMD, 2: always.
   std::byte* const* async_post_process = nullptr;
};

// None unless all of it is as expected
inline std::optional<PostProcessQueueCode> FindPostProcessQueueCode(HMODULE module = nullptr)
{
   auto* const choose_queue = FindFunction<std::byte*>(Patterns::CHOOSE_QUEUE, module);
   auto* const read = FindFunction<std::byte*>(Patterns::CHOOSE_QUEUE_READ, module);
   auto* const swapchain_read = FindFunction<std::byte*>(Patterns::SWAPCHAIN_READ, module);
   if (!choose_queue || !swapchain_read || read != choose_queue + 0x70)
      return std::nullopt;
   auto* const variable = GetOperand<std::byte*>(read, 3);
   if (GetOperand<std::byte*>(swapchain_read, 3) != variable || reinterpret_cast<uintptr_t>(variable) % alignof(std::byte*) != 0 || !IsVariable(variable))
      return std::nullopt;
   return PostProcessQueueCode{.choose_queue = reinterpret_cast<ChoosePostProcessQueue>(choose_queue), .async_post_process = variable};
}

// From one thread at a time, like the class. Once at the device's creation, before the first swapchain, and then before each call of `choose_queue`, or at each
// present without that hook: the engine runs its default.cfg and the command line again after the device's creation. `is_held` has to stay true until the
// game ends, also while nothing is generated.
inline void HoldPostProcessQueue(const PostProcessQueueCode& code, bool is_held, HeldVariable<int32_t>* async_post_process)
{
   async_post_process->Update(GetVariableValue<int32_t>(code.async_post_process), [is_held](int32_t) { return is_held ? std::optional(0) : std::nullopt; });
}
} // namespace DoomEternal
