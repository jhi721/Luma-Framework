#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <guiddef.h>

#include "Shaders/ShaderTypes.hpp"

namespace Luma {
namespace Shaders {
namespace Compiler {
struct DxcStatus
{
   bool loaded = false;
   bool signer_loaded = false;
   std::string path;
   uint64_t version = 0;
};

struct Define
{
   std::string name;
   std::string value;

   friend bool operator==(const Define&, const Define&) = default;
};

struct SourceFile
{
   std::filesystem::path path;
   std::string text;
   std::filesystem::file_time_type write_time{};
};

struct Preprocessed
{
   std::string text;
   std::string messages;
   bool failed = false;
   std::vector<SourceFile> sources; // The files it read, for Compile
   // SPIR-V targets only
   std::vector<std::string> lookups; // Every name it looked for in the roots, found or not
   std::optional<uint64_t> source_hash; // Cache::GetSourceHash of a text that stayed in the helper (ShaderCompilerBridge.hpp)
};

struct Compiled
{
   Bytecode bytecode;
   std::string messages;
   bool failed = false;
};

struct Binding
{
   std::string name;
   uint32_t slot = 0;
   uint32_t space = 0;
};

struct Variable
{
   enum class Kind : uint8_t
   {
      Float,
      Int,
      Uint,
      Bool,
      Other, // Shown as raw words
   };

   std::string name; // Struct members flattened ("a.b")
   std::string type; // "float4"
   uint32_t offset = 0;
   uint32_t size = 0;
   Kind kind = Kind::Other;
   uint32_t rows = 1;
   uint32_t columns = 1;
   uint32_t elements = 0; // Of an array, 0 otherwise
   bool column_major = false; // A matrix stored by columns, each in its own register
};

struct ConstantBuffer
{
   std::string name;
   uint32_t slot = 0;
   uint32_t size = 0;
   uint32_t space = 0; // Vulkan: the descriptor set. D3D layouts are space 0's only.
   std::vector<Variable> variables;
};

bool IsDxilTarget(std::string_view target);
// "ps_6_0" for "ps_5_0"
std::string GetDxilTarget(std::string_view target);
// "ps_6_0_spirv": HLSL compiled for Vulkan. Also a DXIL target by its number: ask this first.
bool IsSpirvTarget(std::string_view target);
// "ps_6_0_own" for "ps_5_0": the target of one of Luma's own programs on Vulkan, before Shaders::GetTarget. Its cbuffers, samplers and UAVs have
// bindings of their own (HLSL's registers of each type start at 0), its vertex shader's Y points down.
std::string GetOwnSpirvTarget(std::string_view target);
inline constexpr uint32_t OWN_SPIRV_CBUFFER_SHIFT = 48; // In space 0 only: Luma's cbuffers have their slots in every shader
inline constexpr uint32_t OWN_SPIRV_SAMPLER_SHIFT = 64;
inline constexpr uint32_t OWN_SPIRV_UAV_SHIFT = 96;
bool IsSignedDxil(std::span<const uint8_t> bytecode);
std::expected<Bytecode, std::string> SignDxil(std::span<const uint8_t> bytecode);
DxcStatus GetDxcStatus();

// The file's text, from `sources` or read into them. Each file is read once.
std::optional<std::string> ReadPath(std::vector<SourceFile>& sources, const std::filesystem::path& path);

// SPIR-V targets in a 32 bit process: by the x64 helper (ShaderCompilerBridge.hpp), as Compile
Preprocessed Preprocess(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target = {});
// `sources`: the preprocessor's, so that an edit between the two isn't cached as the older text's bytecode. Files it doesn't have are added.
Compiled Compile(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target,
   std::string_view entry, std::vector<SourceFile>& sources);

// D3DReflect: `iid` is the API's reflection interface. False if FXC isn't there or the bytecode has no reflection data.
bool Reflect(std::span<const uint8_t> bytecode, REFIID iid, void** reflector);
bool ReflectDxil(std::span<const uint8_t> bytecode, REFIID iid, void** reflector);
std::optional<std::string> Disassemble(std::span<const uint8_t> bytecode);

// The cbuffers DXBC or DXIL bytecode declares (the ones it reads: the compiler drops the others), by name. Empty when stripped.
std::vector<Binding> ReflectConstantBufferBindings(std::span<const uint8_t> bytecode);
std::vector<Binding> ReflectTextureBindings(std::span<const uint8_t> bytecode);

#if DEVELOPMENT
// The cbuffers of DXBC bytecode, from its reflection data: empty when it was stripped
std::vector<ConstantBuffer> ReflectConstantBuffers(std::span<const uint8_t> bytecode);
#endif
} // namespace Compiler
} // namespace Shaders
} // namespace Luma
