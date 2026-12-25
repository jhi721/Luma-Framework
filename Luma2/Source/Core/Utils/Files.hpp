#pragma once

#include <filesystem>
#include <span>
#include <system_error>

namespace Luma {
namespace Utils {
namespace Files {
// Through a file of the writing thread's, renamed: a crash or another thread never leaves a partial file under the name. The error is
// std::errc::io_error when the bytes couldn't be written, else the rename's.
std::error_code WriteAtomically(const std::filesystem::path& path, std::span<const char> bytes);
} // namespace Files
} // namespace Utils
} // namespace Luma
