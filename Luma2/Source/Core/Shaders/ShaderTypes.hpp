#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "Common/ShaderStage.hpp"

namespace Luma {
namespace Shaders {
using Bytecode = std::vector<uint8_t>;

struct Store;

// A resource a compiled shader reads from Luma: a Resources::Database entry, at a register of its stage. Known from its
// reflection (a cbuffer named like an entry); patches add theirs from their recipe.
struct Request
{
   uint32_t entry = 0;
   uint32_t slot = 0;

   friend bool operator==(const Request&, const Request&) = default;
};

struct CompiledShader
{
   Bytecode bytecode;
   std::vector<Request> requests;
   // Vulkan
   std::optional<ShaderStage> stage; // The only one a file's can run in. None for a patch, which has the game's entry points.
   bool luma_set = false; // It uses Luma's descriptor set: the requests' or a static sampler
   std::string unknown_resource; // One it declares there that Luma doesn't have: it can't run
   bool is_patch = false; // The game's module, changed: its entry point is still the game's
};

} // namespace Shaders
} // namespace Luma
