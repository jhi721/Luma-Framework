#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Motion vectors for a Vulkan game that renders none: its vertex shader runs twice, the second time with last frame's buffers, push
// constants, vertices and indices, which it reads from a descriptor set of Luma's. Effects/MotionVectors/Vulkan draws with the result.
namespace Luma {
namespace Shaders {
namespace Patching {
// The bindings of Luma's set
struct MotionVectorBindings
{
   static constexpr uint32_t PARAMETERS = 0; // A uniform buffer, MotionVectorParameters
   static constexpr uint32_t PUSH_CONSTANTS = 1; // A storage buffer (their layout doesn't fit a uniform one): last frame's push constants
   static constexpr uint32_t UNIFORM_BUFFERS = 2;
   static constexpr uint32_t STORAGE_BUFFERS = 10;
   static constexpr uint32_t MAX_BUFFERS = 8; // Of each kind
};

// Of one draw, in std140
struct MotionVectorParameters
{
   std::array<float, 16> reprojection = {}; // The rows, for column vectors: this frame's clip space to last frame's, for a draw without a last one
   std::array<float, 2> scale = {}; // From NDC to the units of the vectors
   std::array<float, 2> unused = {};
   uint32_t matched = 0; // The second run counts, else `reprojection`
   int32_t vertex_delta = 0; // Last frame's first vertex and instance minus this frame's
   int32_t instance_delta = 0;
   uint32_t unused_end = 0;
};

struct SpirvMotionVectorOptions
{
   std::string_view entry_point = "main";
   uint32_t set = 0; // Luma's
   bool previous_vertices = false; // The second run reads other vertex attributes, else this frame's
   uint32_t max_locations = 16; // The device's limit of vertex attributes
};

struct SpirvMotionVectors
{
   struct Buffer
   {
      uint32_t set = 0, binding = 0; // The game's
      bool storage = false;
      uint32_t previous_binding = 0; // In Luma's set
   };

   std::vector<uint32_t> code; // The entry point keeps its name. It writes the position, and to locations 0 and 1 this and last frame's (xyw, scaled).
   std::vector<Buffer> buffers;
   uint64_t locations = 0; // A bit per vertex attribute it reads
   uint32_t previous_location = 0; // What is added to a location for the previous vertices' attribute
   bool push_constants = false;
   bool texel_buffers = false; // It reads one, whose content is this frame's in both runs
   bool vertex_index = false; // It reads the vertex' index: `vertex_delta` counts
   bool instance_index = false; // And the instance's
};

// The vertex shader that runs twice, or why it can't
std::expected<SpirvMotionVectors, std::string> AddSpirvMotionVectors(std::span<const uint32_t> words, const SpirvMotionVectorOptions& options);
// Its pixel shader ("main"), which writes last frame's position minus this frame's to location 0
std::vector<uint32_t> MakeSpirvMotionVectorPixelShader();
// The module with the position of its vertex shaders declared invariant, so that another pipeline with the same calculation gets the same depth. Empty when
// there is nothing to change.
std::optional<std::vector<uint32_t>> MakeSpirvPositionInvariant(std::span<const uint32_t> words);
} // namespace Patching
} // namespace Shaders
} // namespace Luma
