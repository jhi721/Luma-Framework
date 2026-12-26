#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// A shader that replaces one of DXVK's by its key is written with D3D's registers and semantics, which DXVK numbers its own way: differently per
// version, GPU vendor and even per pipeline of one shader. What each number is of is in the names DXVK gives to the variables of its SPIR-V.
//
// D3D11: register(t#), (s#), (b#) and (u#) are the game's. D3D9: a texture and its sampler are t# and s# of the same number, and the float constants a
// cbuffer in b0 with each one at its register, "float4 scale : packoffset(c3)".
namespace Luma::Shaders::DxvkBindings {
// Where a shader of DXVK's has what it reads
struct Layout
{
   enum class Kind : uint8_t
   {
      Image,
      CombinedImage, // With its sampler, which a separate image and sampler can both read
      StorageImage,
      TexelBuffer,
      StorageTexelBuffer,
      StorageBuffer,
      UniformBuffer,
      Sampler,
   };

   struct Resource
   {
      char type = 't'; // Of the register: t, u, b or s
      uint32_t slot = 0;
      Kind kind = Kind::Image;
      uint32_t dimension = 0; // An image's, SPIR-V's
      uint32_t set = 0;
      uint32_t binding = 0;
   };

   // Of a sampler in an array with all of them: 16 bits of the push constants
   struct SamplerIndex
   {
      uint32_t slot = 0;
      uint32_t offset = 0; // Of the dword
      uint32_t shift = 0;
   };

   struct Place
   {
      bool in_memory = false;
      bool is_storage = false; // A storage buffer, for more than a uniform buffer can have
      uint32_t set = 0, binding = 0; // Of a buffer that's bound
      uint32_t address_offset = 0; // Of its address in the push constants, for one in memory

      friend bool operator==(const Place&, const Place&) = default;
   };

   // D3D9's float constants from `first` on
   struct Constants
   {
      uint32_t first = 0;
      uint32_t count = 0;
      Place place;
      uint32_t offset = 0;
   };

   // Of the inputs and outputs, without the ones that have no location
   struct Semantic
   {
      std::string name; // Lower case, with its number: "texcoord0"
      bool output = false;
      uint32_t location = 0;
      uint32_t component = 0;
   };

   std::vector<Resource> resources;
   std::vector<SamplerIndex> sampler_indices;
   std::optional<Place> sampler_heap; // The array's binding
   std::vector<Constants> constants;
   // They have no names where DXVK gives the shader their address (AMD, 3.x): it's all that the game's shader reads, in the order of the registers
   std::optional<Constants> unnamed_constants;
   std::string constants_error; // Why the shader's float constants aren't in the two above. Empty if it reads none.
   std::vector<Semantic> semantics;
   bool has_semantics = true; // Not in D3D11's up to 2.x: "v1"
};

Layout Read(std::span<const uint32_t> words);
// The replacement with what it reads where `layout` has it. The error is something the game's shader doesn't have, or that can't be moved.
std::expected<std::vector<uint32_t>, std::string> Apply(std::span<const uint32_t> words, const Layout& layout);

// ---- The shaders of the game's that DXVK made ----

struct Shader
{
   std::string key;
   uint32_t key_hash = 0; // DxvkKey::GetHash
   Layout layout;
};

// Any thread, at each creation: nothing for a shader that isn't DXVK's
void Track(uint32_t hash, std::span<const uint8_t> bytecode);
// Any thread, by the hash of the SPIR-V: null for one that isn't DXVK's. They are never freed. One load of an atomic without DXVK.
const Shader* Find(uint32_t hash);
// The registers of the float constants that were found, for the dev MCP: "c0 to c3, c5"
std::string DescribeConstants(const Layout& layout);

// Float constants that were asked for in vain, or that a shader has and nobody can ask for
struct ConstantErrors
{
   uint32_t shaders = 0; // With a Layout::constants_error
   uint64_t failed_reads = 0; // By a shader and registers that it doesn't have, or not where they can be found
   std::string last;
};

// Any thread, for each such read. Logged once for each reason.
void OnConstantsNotFound(uint32_t hash, std::string_view reason);
ConstantErrors GetConstantErrors();
// 0 for one that isn't DXVK's
uint32_t GetKeyHash(uint32_t hash);
} // namespace Luma::Shaders::DxvkBindings
