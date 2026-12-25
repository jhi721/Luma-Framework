#pragma once

namespace Luma {
namespace Effects {
namespace FG {
// Settings::Storage::AddMigration: up to the toggle's version, the provider had Off as its first option, and nothing else turned it off
bool MigrateSettings();
} // namespace FG
} // namespace Effects
} // namespace Luma
