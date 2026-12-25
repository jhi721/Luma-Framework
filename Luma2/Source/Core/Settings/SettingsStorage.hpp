#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "Settings/Settings.hpp"

namespace Luma {
namespace Settings {
namespace Storage {
// Settings with Visibility::Development are only read and written by Development builds. Others leave what the file has for them.
// A missing file is fine, values of the wrong type are skipped. Saves the file if a migration changed it.
bool Load(const std::filesystem::path& path);
// Applies this setting's value from the loaded document, including keys registered after startup.
void ApplySaved(const Setting& setting);
bool Save(const std::filesystem::path& path);
// Changes the values of an older version's file (with Read and Write) before the settings take theirs. Returns whether it did. Before Load.
using Migration = bool (*)();
void AddMigration(Migration migration);
// What the loaded file has there, whatever setting it's of: an enum's label is a string
std::optional<Value> Read(Placement place);
void Write(Placement place, const Value& value);
std::string ReadString(Placement place);
// Empty text clears only the named field, preserving unknown siblings.
void WriteString(Placement place, std::string_view text);
void Reset();
} // namespace Storage
} // namespace Settings
} // namespace Luma
