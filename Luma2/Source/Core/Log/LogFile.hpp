#pragma once

#include <filesystem>

namespace Luma {
namespace Log {
// Truncates the file, then flushes buffered startup messages into it. Safe under the loader lock.
// Another process of the folder, e.g. the game's launcher, can have it: then "<name>.2" and so on.
void Open(const std::filesystem::path& path);
// The open file's, empty without one
std::filesystem::path GetPath();
void Close();
} // namespace Log
} // namespace Luma
