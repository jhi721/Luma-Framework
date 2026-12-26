#include "Utils/Files.hpp"

#include <format>
#include <fstream>

#include <Windows.h>

namespace Luma {
namespace Utils {
namespace Files {
std::error_code WriteAtomically(const std::filesystem::path& path, std::span<const char> bytes)
{
   std::error_code error;
   std::filesystem::create_directories(path.parent_path(), error);
   error.clear(); // The write tells
   std::filesystem::path temporary = path;
   temporary += std::format(L".{}.tmp", GetCurrentThreadId());
   {
      std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
      stream.write(bytes.data(), std::streamsize(bytes.size()));
      stream.close(); // The last of it is only written now
      if (!stream)
         error = std::make_error_code(std::errc::io_error);
   }
   if (!error)
      std::filesystem::rename(temporary, path, error);
   if (std::error_code ignored; error)
      std::filesystem::remove(temporary, ignored);
   return error;
}
} // namespace Files
} // namespace Utils
} // namespace Luma
