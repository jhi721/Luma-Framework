#include "Resources/DdsFile.hpp"

#include <algorithm>
#include <format>
#include <fstream>
#include <system_error>

#include "Utils/DXGI/DXGIFormat.hpp"

namespace Luma {
namespace Resources {
namespace Textures {
namespace {
constexpr uint32_t FourCC(const char (&text)[5])
{
   return uint32_t(uint8_t(text[0])) | uint32_t(uint8_t(text[1])) << 8 | uint32_t(uint8_t(text[2])) << 16 | uint32_t(uint8_t(text[3])) << 24;
}

// The file's layout: Microsoft's DDS_HEADER and DDS_HEADER_DXT10, after the magic number
struct Header
{
   uint32_t magic;
   uint32_t size;
   uint32_t flags;
   uint32_t height;
   uint32_t width;
   uint32_t pitch;
   uint32_t depth;
   uint32_t mips;
   uint32_t reserved[11];
   uint32_t format_size;
   uint32_t format_flags;
   uint32_t four_cc;
   uint32_t bits[5];
   uint32_t caps;
   uint32_t caps2;
   uint32_t caps3;
   uint32_t caps4;
   uint32_t reserved2;
};

static_assert(sizeof(Header) == 128);

struct Dx10Header
{
   uint32_t format;
   uint32_t dimension; // D3D10_RESOURCE_DIMENSION
   uint32_t misc_flags;
   uint32_t layers;
   uint32_t misc_flags2;
};

DXGI_FORMAT GetLegacyFormat(uint32_t four_cc)
{
   switch (four_cc)
   {
   case FourCC("DXT1"): return DXGI_FORMAT_BC1_UNORM;
   case FourCC("DXT3"): return DXGI_FORMAT_BC2_UNORM;
   case FourCC("DXT5"): return DXGI_FORMAT_BC3_UNORM;
   case FourCC("ATI1"):
   case FourCC("BC4U"): return DXGI_FORMAT_BC4_UNORM;
   case FourCC("ATI2"):
   case FourCC("BC5U"): return DXGI_FORMAT_BC5_UNORM;
   default: return DXGI_FORMAT_UNKNOWN;
   }
}
} // namespace

uint64_t GetMipSize(DXGI_FORMAT format, uint32_t width, uint32_t height, uint32_t depth, uint32_t mip)
{
   const uint64_t w = std::max(width >> mip, 1u);
   const uint64_t h = std::max(height >> mip, 1u);
   const uint64_t d = std::max(depth >> mip, 1u);
   const uint64_t bits = Utils::Format::DXGI::GetBitsPerPixel(format);
   return Utils::Format::DXGI::IsBlockCompressed(format) ? (w + 3) / 4 * ((h + 3) / 4) * d * bits * 16 / 8 : (w * bits + 7) / 8 * h * d;
}

std::expected<DdsFile, std::string> ReadDds(const std::filesystem::path& path)
{
   std::error_code error;
   uint64_t left = std::filesystem::file_size(path, error);
   std::ifstream stream(path, std::ios::binary);
   if (error || !stream)
      return std::unexpected("the file can't be opened");
   const auto read = [&](void* target, uint64_t size) {
      left -= std::min(left, size);
      return bool(stream.read(static_cast<char*>(target), std::streamsize(size)));
   };
   Header header = {};
   if (!read(&header, sizeof(header)))
      return std::unexpected("it's cut short");
   if (header.magic != FourCC("DDS ") || header.size != 124)
      return std::unexpected("it isn't a .dds file");
   constexpr uint32_t CAPS2_CUBE = 0x200;
   constexpr uint32_t CAPS2_VOLUME = 0x200000;
   DdsFile file = {.width = header.width, .height = std::max(header.height, 1u), .mips = std::max(header.mips, 1u)};
   if (header.four_cc == FourCC("DX10"))
   {
      Dx10Header dx10 = {};
      if (!read(&dx10, sizeof(dx10)))
         return std::unexpected("it's cut short");
      constexpr uint32_t DIMENSION_1D = 2;
      constexpr uint32_t DIMENSION_3D = 4;
      constexpr uint32_t MISC_CUBE = 0x4;
      file.format = DXGI_FORMAT(dx10.format);
      file.cube = (dx10.misc_flags & MISC_CUBE) != 0;
      file.layers = std::max(dx10.layers, 1u) * (file.cube ? 6 : 1);
      file.dimension = dx10.dimension == DIMENSION_1D ? DdsFile::Dimension::_1D : (dx10.dimension == DIMENSION_3D ? DdsFile::Dimension::_3D : DdsFile::Dimension::_2D);
   }
   else
   {
      file.format = GetLegacyFormat(header.four_cc);
      file.cube = (header.caps2 & CAPS2_CUBE) != 0;
      file.layers = file.cube ? 6 : 1;
      file.dimension = (header.caps2 & CAPS2_VOLUME) ? DdsFile::Dimension::_3D : DdsFile::Dimension::_2D;
   }
   if (file.dimension == DdsFile::Dimension::_3D)
      file.depth = std::max(header.depth, 1u);
   if (Utils::Format::DXGI::GetBitsPerPixel(file.format) == 0)
      return std::unexpected("its format isn't supported: save it with a DX10 header");
   constexpr uint32_t MAX_SIDE = 16384;
   constexpr uint32_t MAX_MIPS = 15;
   if (file.width == 0 || file.width > MAX_SIDE || file.height > MAX_SIDE || file.depth > MAX_SIDE || file.layers > MAX_SIDE || file.mips > MAX_MIPS)
      return std::unexpected("its size isn't a texture's");
   uint64_t size = 0;
   for (uint32_t mip = 0; mip < file.mips; mip++)
      size += GetMipSize(file.format, file.width, file.height, file.depth, mip) * file.layers;
   if (left < size)
      return std::unexpected(std::format("it's cut short ({} bytes of {})", left, size));
   file.data.resize(size_t(size));
   if (!read(file.data.data(), size))
      return std::unexpected("it can't be read");
   return file;
}
} // namespace Textures
} // namespace Resources
} // namespace Luma
