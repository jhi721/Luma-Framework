// Which settings each build reads from the TOML file and writes to it, and what it makes of an older version's. Run.cmd builds it as Development, Test and Publishing.
// Exit code: the failures.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/FrameGenerationMigration.hpp"
#include "Log/Log.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"

using namespace Luma;

#if DEVELOPMENT
constexpr bool IS_DEVELOPMENT = true;
#else
constexpr bool IS_DEVELOPMENT = false;
#endif

void Log::Write(Level, std::string_view message)
{
   std::printf("  log: %.*s\n", int(message.size()), message.data());
}

#if DEVELOPMENT || TEST
void Notifications::Assert(std::string_view expression, std::string_view, const char*, int)
{
   std::printf("  assert: %.*s\n", int(expression.size()), expression.data());
}
#endif

namespace {
constexpr Settings::Id<float> PLAYER = {"Luma.Display.Player"};
constexpr Settings::Id<bool> TESTER = {"Luma.Swapchain.Tester"};
constexpr Settings::Id<int32_t> DEVELOPER = {"Development.Composition.Developer"};

int failures = 0;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

std::string ReadText(const std::filesystem::path& path)
{
   std::ifstream file(path);
   return {std::istreambuf_iterator<char>(file), {}};
}

// A new start of the mod, whose default for the developer's setting is `developer_default`
void Start(int32_t developer_default)
{
   Settings::Clear();
   Settings::Storage::Reset();
   const Settings::Setting settings[] = {
      {.key = PLAYER.key, .default_value = 1.f},
      {.key = TESTER.key, .visibility = Settings::Visibility::Test, .default_value = false},
      {.key = DEVELOPER.key, .visibility = Settings::Visibility::Development, .default_value = 0},
   };
   Check(Settings::Register(settings, Settings::Kind::Luma), "the settings register");
   // As a game's Init does
   Settings::SetDefault(DEVELOPER, developer_default);
}

// ---- Frame generation, whose provider had Off as its first option before it had a toggle ----

using Effects::FG::Keys::FG_ENABLED, Effects::FG::Keys::FG_PROVIDER;
constexpr std::string_view PROVIDERS[] = {"Auto", "DLSS-G", "XeSS-FG", "FSR FG"};

void StartFrameGeneration(const std::filesystem::path& path)
{
   Settings::Clear();
   Settings::Storage::Reset();
   const Settings::Setting settings[] = {
      {.key = FG_ENABLED.key, .default_value = false},
      {.key = FG_PROVIDER.key, .default_value = 0, .enum_labels = PROVIDERS},
   };
   Settings::Register(settings, Settings::Kind::Luma);
   Settings::Storage::AddMigration(&Effects::FG::MigrateSettings);
   Settings::Storage::Load(path);
}

bool Has(bool enabled, std::string_view provider)
{
   return Settings::Get(FG_ENABLED) == enabled && PROVIDERS[Settings::Get(FG_PROVIDER)] == provider;
}

void TestFrameGeneration(const std::filesystem::path& path)
{
   const auto start_with = [&](std::string_view lines) {
      std::ofstream(path) << "[Luma.FrameGeneration]\n"
                          << lines << "\nMultiplier = \"3x\"\n";
      StartFrameGeneration(path);
   };

   struct Old
   {
      std::string_view value;
      bool enabled;
      std::string_view provider;
      const char* name;
   };

   constexpr Old OLD[] = {
      {"\"Off\"", false, "Auto", "an old Off is the toggle off, and Auto"},
      {"\"Auto\"", true, "Auto", "an old Auto is on"},
      {"\"DLSS-G\"", true, "DLSS-G", "an old DLSS-G is on"},
      {"\"XeSS-FG\"", true, "XeSS-FG", "an old XeSS-FG is on"},
      {"\"FSR FG\"", true, "FSR FG", "an old FSR FG is on"},
      {"0", false, "Auto", "an old index 0 was Off"},
      {"2", true, "DLSS-G", "an old index 2 was DLSS-G"},
      {"4", true, "FSR FG", "an old index 4 was FSR FG"},
      {"\"Unknown\"", false, "Auto", "an unknown one is off, as it was"},
   };
   for (const Old& old : OLD)
   {
      start_with("Provider = " + std::string(old.value));
      Check(Has(old.enabled, old.provider), old.name);
   }

   start_with("Provider = \"DLSS-G\"");
   const std::string text = ReadText(path);
   Check(text.contains("Enabled = true") && text.contains("Provider = \"DLSS-G\"") && text.contains("Multiplier = \"3x\""), "the migrated file is saved at once, with the rest of it");
   Settings::Set(FG_ENABLED, false);
   Settings::Storage::Save(path);
   StartFrameGeneration(path);
   Check(Has(false, "DLSS-G"), "it's migrated once: turned off, it stays so, and the provider is kept");
   start_with("Enabled = true\nProvider = 2");
   Check(Has(true, "XeSS-FG"), "an index next to the toggle is one of today's options");
   start_with("Enabled = true\nProvider = \"Off\"");
   Check(Has(false, "Auto"), "an older version, run again, turned it off");
   std::filesystem::remove(path);
   StartFrameGeneration(path);
   Check(Has(false, "Auto") && !std::filesystem::exists(path), "without a file there is nothing to migrate");
}
} // namespace

int main()
{
   const std::filesystem::path path = "Luma.toml";

   // The first start writes the file
   std::filesystem::remove(path);
   Start(1);
   Check(Settings::Storage::Load(path) && Settings::Storage::Save(path), "a missing file loads, and is written");
   std::string text = ReadText(path);
   Check(text.contains("Player") && text.contains("Tester"), "the player's and the testers' settings are in the file");
   Check(text.contains("Developer") == IS_DEVELOPMENT, "the developer's is only written by Development");

   // A file of an older version, or of a Development build
   std::ofstream(path) << "[Luma.Display]\nPlayer = 3.0\n\n[Luma.Swapchain]\nTester = true\n\n[Development.Composition]\nDeveloper = 7\n";
   Start(2);
   Check(Settings::Storage::Load(path), "an older file loads");
   Check(Settings::Get(PLAYER) == 3.f && Settings::Get(TESTER), "the player's and the testers' saved values apply");
   Check(Settings::Get(DEVELOPER) == (IS_DEVELOPMENT ? 7 : 2), "the developer's saved value only applies in Development");
   Settings::Storage::ApplySaved(*Settings::Find(DEVELOPER.key));
   Check(Settings::Get(DEVELOPER) == (IS_DEVELOPMENT ? 7 : 2), "neither when it's registered after the file loaded");

   Settings::Set(PLAYER, 4.f);
   Check(Settings::Storage::Save(path), "it saves");
   Start(2);
   Settings::Storage::Load(path);
   Check(Settings::Get(PLAYER) == 4.f, "a changed value is saved");
   text = ReadText(path);
   Check(text.contains("Developer = 7"), "what a Development build saved stays in the file");

   TestFrameGeneration(path);
   std::filesystem::remove(path);
   std::printf("%d failures\n", failures);
   return failures;
}
