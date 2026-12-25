// Which settings each build reads from the TOML file and writes to it. Run.cmd builds it as Development, Test and Publishing.
// Exit code: the failures.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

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

   std::filesystem::remove(path);
   std::printf("%d failures\n", failures);
   return failures;
}
