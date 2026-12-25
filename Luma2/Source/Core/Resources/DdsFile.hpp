#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <vector>

#include <dxgiformat.h>

namespace Luma {
namespace Resources {
namespace Textures {
// A .dds file's contents, for an API DirectXTex has no loader for
struct DdsFile
{
   enum class Dimension : uint8_t
   {
      _1D,
      _2D,
      _3D,
   };

   Dimension dimension = Dimension::_2D;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   uint32_t width = 0;
   uint32_t height = 1;
   uint32_t depth = 1;
   uint32_t mips = 1;
   uint32_t layers = 1; // A cube's faces count
   bool cube = false;
   std::vector<std::byte> data; // Tightly packed: each layer's mips, the largest first
};

// Bytes of one mip of one layer, tightly packed. 0 for a format whose size isn't known.
uint64_t GetMipSize(DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t depth, uint32_t mip);

// The error says why it can't be read
std::expected<DdsFile, std::string> ReadDds(const std::filesystem::path& path);
} // namespace Textures
} // namespace Resources
} // namespace Luma
