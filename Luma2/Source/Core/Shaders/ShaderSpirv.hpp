#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Common/ShaderStage.hpp"
#include "Shaders/ShaderCompiler.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderStages.hpp"
#include "Utils/Hash.hpp"

namespace Luma {
namespace Shaders {
namespace Spirv {
// The register space push constants are listed under: they are in no descriptor set
inline constexpr uint32_t PUSH_CONSTANT_SPACE = 1000;

// A descriptor it uses, as a pipeline layout and the views bound to it need to know it
struct Descriptor
{
   enum class Kind : uint8_t
   {
      Sampler,
      SampledImage,
      StorageImage,
      UniformBuffer,
      StorageBuffer,
      // HLSL's Buffer<> and RWBuffer<>
      UniformTexelBuffer,
      StorageTexelBuffer,
      Other, // Combined samplers, subpass inputs: no HLSL of Luma's makes one
   };

   enum class Dimension : uint8_t
   {
      _1D,
      _2D,
      _3D,
      Cube,
      Other,
   };

   enum class Numeric : uint8_t
   {
      Float,
      Int,
      Uint,
   };

   std::string name;
   uint32_t space = 0;
   uint32_t slot = 0;
   Kind kind = Kind::Other;
   bool array = false; // Of descriptors
   Numeric numeric = Numeric::Float; // Of an image or a texel buffer
   // An image's
   Dimension dimension = Dimension::Other;
   bool arrayed = false;
   bool multisampled = false;
};

// A Vulkan shader module, read with the D3D terms of the dev tools: a descriptor set is a register space, a binding a register
struct Module
{
   std::optional<ShaderStage> stage; // Of the entry point, empty for a stage Luma doesn't know
   StageSet stages; // Of all the entry points
   std::string entry_point;
   std::vector<Descriptor> descriptors; // Of all the entry points, as all but the inputs and outputs is
   Container::Bindings bindings;
   std::vector<Compiler::ConstantBuffer> constant_buffers;
   uint32_t push_constants_end = 0; // Of the declared block, in bytes. `bindings` has it in whole registers.
   uint32_t render_targets = 0; // A bit per location the pixel shader writes
   uint32_t inputs = 0; // A bit per location a vertex or pixel shader reads
};

// A module's, in `bytecode` itself. Empty for bytecode that isn't SPIR-V.
std::span<const uint32_t> GetWords(std::span<const uint8_t> bytecode);
bool IsSpirv(std::span<const uint8_t> bytecode);
// With the first entry point of `stage`, or of any. Empty for bytecode that isn't SPIR-V or is cut short, and without that entry point.
std::optional<Module> Reflect(std::span<const uint8_t> bytecode, std::optional<ShaderStage> stage = {});

// A module's code on its way through the features that look at a new one: its hash and what it declares are found out once, when the first asks.
// For one thread, while the game's code lives.
class Code
{
public:
   explicit Code(std::span<const uint8_t> bytecode)
       : bytecode(bytecode)
   {
   }

   std::span<const uint8_t> GetBytecode() const { return bytecode; }

   uint32_t GetHash()
   {
      if (!hash)
         hash = Utils::Hash::CRC32(bytecode);
      return *hash;
   }

   // As Reflect without a stage
   const std::optional<Module>& GetModule()
   {
      if (!module)
         module.emplace(Reflect(bytecode));
      return *module;
   }

private:
   std::span<const uint8_t> bytecode;
   std::optional<uint32_t> hash;
   std::optional<std::optional<Module>> module;
};

// The code with its storage images of `formats` (SpvImageFormat) declared without a format, so they fit views of any other. Empty when it has
// none, an error when the result wouldn't be valid. What they write to an r11f_g11f_b10f one stays in its range, at least 0, finite and with an alpha of 1,
// unless `keeps_range` is off.
std::expected<std::vector<uint32_t>, std::string> RemoveStorageFormats(std::span<const uint32_t> words, std::span<const uint32_t> formats, bool keeps_range = true);
// "ps_spirv", as "ps_5_0" for D3D
std::string GetTarget(ShaderStage stage);
// A file of the Vulkan SDK's "Bin" folder, empty without the SDK (VULKAN_SDK) or the file
std::filesystem::path FindSdkFile(std::wstring_view name);
// With the Vulkan SDK's SPIRV-Tools: empty without the SDK (VULKAN_SDK), or for a broken module
std::optional<std::string> Disassemble(std::span<const uint8_t> bytecode);
} // namespace Spirv
} // namespace Shaders
} // namespace Luma
