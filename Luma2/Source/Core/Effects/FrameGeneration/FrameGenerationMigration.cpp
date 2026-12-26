#include "Effects/FrameGeneration/FrameGenerationMigration.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include "Settings/Settings.hpp"
#include "Settings/SettingsStorage.hpp"

namespace Luma {
namespace Effects {
namespace FG {
namespace {
constexpr std::array<std::string_view, 2> TABLES = {"Luma", "FrameGeneration"};
constexpr Settings::Placement ENABLED = {TABLES, "Enabled"};
constexpr Settings::Placement PROVIDER = {TABLES, "Provider"};
constexpr std::array<std::string_view, 5> OLD_OPTIONS = {"Off", "Auto", "DLSS-G", "XeSS-FG", "FSR FG"};
} // namespace

bool MigrateSettings()
{
   const std::optional<Settings::Value> saved = Settings::Storage::Read(PROVIDER);
   if (!saved)
      return false;
   const bool has_toggle = Settings::Storage::Read(ENABLED).has_value();
   std::string provider;
   if (const std::string* label = std::get_if<std::string>(&*saved))
      provider = *label;
   // Written by hand. With the toggle in the file it counts today's options.
   else if (const int32_t* index = std::get_if<int32_t>(&*saved); index && !has_toggle)
      provider = OLD_OPTIONS[size_t(std::clamp(*index, 0, int32_t(OLD_OPTIONS.size()) - 1))];
   const bool is_off = provider == OLD_OPTIONS[0];
   // With the toggle in the file, only an older version run since then has written Off
   if (!std::ranges::contains(OLD_OPTIONS, provider) || (has_toggle && !is_off))
      return false;
   Settings::Storage::Write(ENABLED, !is_off);
   Settings::Storage::Write(PROVIDER, is_off ? std::string("Auto") : provider);
   return true;
}
} // namespace FG
} // namespace Effects
} // namespace Luma
