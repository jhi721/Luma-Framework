#include "Utils/Strings.hpp"

#include <ranges>

#include <Windows.h>

namespace Luma {
namespace Utils {
namespace Strings {
std::string ToUtf8(const std::filesystem::path& path)
{
   const std::u8string text = path.u8string();
   return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::string ToUtf8(std::wstring_view text)
{
   if (text.empty())
      return {};
   const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
   std::string result(size_t(size), '\0');
   WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), result.data(), size, nullptr, nullptr);
   return result;
}

std::vector<std::string_view> SplitList(std::string_view text)
{
   std::vector<std::string_view> parts;
   for (const auto split : std::views::split(text, ','))
   {
      const std::string_view part(split.begin(), split.end());
      if (const size_t first = part.find_first_not_of(' '); first != std::string_view::npos)
         parts.push_back(part.substr(first, part.find_last_not_of(' ') - first + 1));
   }
   return parts;
}

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b)
{
   return CompareStringOrdinal(a.data(), int(a.size()), b.data(), int(b.size()), TRUE) == CSTR_EQUAL;
}
} // namespace Strings
} // namespace Utils
} // namespace Luma
