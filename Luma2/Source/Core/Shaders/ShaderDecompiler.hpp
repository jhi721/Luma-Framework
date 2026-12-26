#pragma once

#if DEVELOPMENT
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "Shaders/ShadersModule.hpp"

namespace Luma {
namespace Shaders {
namespace Decompiler {
enum class State : uint8_t
{
   Idle,
   Running,
   Ready,
   Failed,
};

struct Result
{
   State state = State::Idle;
   bool cached = false;
   std::string tool; // "cmd_Decompiler.exe", "decomp.exe" or "spirv-cross.exe"
   std::string hlsl; // GLSL for SPIR-V that HLSL has no words for
   std::string error;
};

// Returns current cached/in-progress result for (hash, tag) where tag is e.g. "original" or "patched"
Result GetResult(uint32_t hash, std::string_view tag);
// Queues only if uncached and idle; persists results in Luma/Shaders/Cache/Decomp.
void Request(uint32_t hash, std::string_view tag, Bytecode bytecode);
// The same on the calling thread, which waits for it
Result Decompile(uint32_t hash, std::string_view tag, const Bytecode& bytecode);
// Where its text is kept
std::filesystem::path GetFile(uint32_t hash, std::string_view tag);
// The source file as Luma resolves it, with the game's root taking precedence over Global's.
std::filesystem::path FindSourceFile(std::string_view file);
// Reads an HLSL file from the shader roots (optionally preprocessed with #includes inlined).
std::optional<std::string> ReadReplacementSource(std::string_view file, bool inline_includes);
} // namespace Decompiler
} // namespace Shaders
} // namespace Luma
#endif
