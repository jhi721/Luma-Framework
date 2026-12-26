#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "Shaders/ShadersModule.hpp"

namespace Luma {
namespace Shaders {
namespace Cache {
// All cache operations are safe from any thread.
// Ignore #line paths, which do not reach non-debug bytecode, so caches are portable between machines.
uint64_t GetSourceHash(std::string_view preprocessed);
uint64_t GetKey(uint64_t source_hash, std::string_view target, std::string_view entry);

// Patched bytecode (Shaders::Patching): the game shader's hash with everything its patch was made from. Separate from source keys.
uint64_t GetPatchKey(uint32_t hash, std::string_view patch);

// Persistent entries live in Luma/Shaders/Cache.
std::optional<Bytecode> ReadShader(uint64_t key);
void WriteShader(uint64_t key, std::span<const uint8_t> bytecode);

// What a preprocessed file was made of, as its owner serialized it (Compiler::Bridge)
std::optional<std::string> ReadInputs(uint64_t key);
void WriteInputs(uint64_t key, std::string_view text);

// The reflection of a game shader, as its owner serialized it
std::optional<std::string> ReadReflection(uint32_t hash);
void WriteReflection(uint32_t hash, std::string_view text);

// The patch index: which patches matched their shader and which didn't, so a later boot patches nothing it has an answer for
std::optional<std::string> ReadPatchIndex();
void WritePatchIndex(std::string_view text);
} // namespace Cache
} // namespace Shaders
} // namespace Luma
