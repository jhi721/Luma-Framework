#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Luma {
namespace Utils {
namespace Strings {
// Doesn't throw on characters the ANSI code page can't represent, unlike path::string().
std::string ToUtf8(const std::filesystem::path& path);
std::string ToUtf8(std::wstring_view text);

// Disambiguates literals and C strings from the path and wstring_view overloads.
inline std::string ToUtf8(const wchar_t* text) { return ToUtf8(std::wstring_view(text)); }

// The parts between commas, without the spaces around them and the empty ones. They point into `text`.
std::vector<std::string_view> SplitList(std::string_view text);

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b);
} // namespace Strings
} // namespace Utils
} // namespace Luma
