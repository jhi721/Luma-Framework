// Core's frame generation settings (Effects/FrameGeneration): what the user can pick, and what they are told when it waits for a swapchain or a restart.
// No device or driver is needed.

#include <cstdio>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "Compatibility/CompatibilityModule.hpp"
#include "DeviceData/DeviceData.hpp"
#include "Display/DisplayKeys.hpp"
#include "Display/Swapchain.hpp"
#include "Effects/FrameGeneration/FrameGenerationKeys.hpp"
#include "Effects/FrameGeneration/FrameGenerationMigration.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/LowLatency/LowLatencyModule.hpp"
#include "Effects/SMAA/SmaaModule.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Settings/SettingsStorage.hpp"
#include "Shaders/Shaders.hpp"
#include "System/MonitorDisplay.hpp"

using namespace Luma;
using namespace Luma::Effects;

namespace {
int failures = 0;

void Check(bool passed, const char* what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what);
   failures += passed ? 0 : 1;
}

struct
{
   std::map<std::string, Settings::Value, std::less<>> settings, launch_settings;
   std::vector<Settings::Setting> descriptors;
   std::vector<Settings::Compatibility::Rule> rules;
   Settings::Storage::Migration migration = nullptr;
   Api api = Api::D3D12; // The game's
   bool compatibility_mode = false;
   std::set<std::string> resources;
} world;

void Turn(bool on)
{
   world.settings[std::string(FG::Keys::FG_ENABLED.key)] = on;
}

void Pick(FG::Provider provider)
{
   world.settings[std::string(FG::Keys::FG_PROVIDER.key)] = int32_t(provider);
}

// The game starts with these settings
void Launch(FG::Provider provider, bool on = true)
{
   world.settings.clear();
   Pick(provider);
   Turn(on);
   world.launch_settings = world.settings;
}

void TestSettings()
{
   const auto get_reason = [](std::string_view id) -> std::string {
      for (const Settings::Compatibility::Rule& rule : world.rules)
         if (rule.id == id)
            return rule.check().value_or("");
      return "no rule";
   };
   const auto find = [](std::string_view key) -> const Settings::Setting& { return *Settings::Find(key); };

   const Settings::Setting &toggle = find(FG::Keys::FG_ENABLED.key), &provider = find(FG::Keys::FG_PROVIDER.key);
   Check(&toggle == &world.descriptors.front() && toggle.default_value == Settings::Value(false), "settings: the toggle comes first and is off by default");
   Check(provider.default_value == Settings::Value(int32_t(FG::Provider::Auto)) && provider.enum_labels.size() == size_t(FG::Provider::Count) &&
         provider.enum_labels[size_t(FG::Provider::Auto)] == "Auto" && provider.enum_labels[size_t(FG::Provider::DlssG)] == FG::GetTypeName(FG::Type::DlssG) &&
         provider.enum_labels[size_t(FG::Provider::XeSSFG)] == FG::GetTypeName(FG::Type::XeSSFG) && provider.enum_labels[size_t(FG::Provider::FsrFg)] == FG::GetTypeName(FG::Type::FsrFg),
      "settings: the provider is Auto by default, and each label is its option's");
   Check(world.migration == &FG::MigrateSettings, "settings: an older version's file is migrated");

   FG::PublishRuntimeInfo({});
   Launch(FG::Provider::DlssG, false);
   Check(FG::GetProvider() == FG::Provider::Off && FG::GetCandidates(FG::GetProvider(), 0).empty() && !FG::IsSelected(), "settings: the toggle turns the picked provider off");
   Check(!get_reason("fg.multiplier-off").empty() && !get_reason("fg.fps-limiter-off").empty(), "settings: the multiplier and the limiter wait for the toggle");
   Turn(true);
   Check(FG::GetProvider() == FG::Provider::DlssG && FG::GetCandidates(FG::GetProvider(), 0) == std::vector{FG::Type::DlssG} && FG::IsSelected(), "settings: turned on, the provider is the one picked before");
   Check(get_reason("fg.multiplier-off").empty() && get_reason("fg.fps-limiter-off").empty(), "settings: and they can be changed");

   // Which of the two says that it needs a restart
   const auto get_pending = [&] {
      const std::string pending = std::string(Settings::IsRestartPending(toggle) ? "toggle " : "") + (Settings::IsRestartPending(provider) ? "provider" : "");
      return FG::IsRestartPending() == !pending.empty() ? pending : "IsRestartPending is wrong";
   };
   Launch(FG::Provider::Auto, false);
   Check(get_pending().empty(), "restart: none while it's off");
   Turn(true);
   Check(get_pending() == "toggle ", "restart: turned on without a provider since launch, the toggle needs one");
   Pick(FG::Provider::FsrFg);
   Check(get_pending() == "toggle ", "restart: with another provider picked too, still the toggle alone, as none runs until then");
   Turn(false);
   Check(get_pending().empty(), "restart: turned off again, none, whatever is picked");
   Launch(FG::Provider::DlssG);
   Pick(FG::Provider::FsrFg);
   Check(get_pending() == "provider", "restart: another provider than at launch needs one");
   FG::PublishRuntimeInfo({.active_provider = FG::Type::FsrFg});
   Launch(FG::Provider::Auto, false); // Its swapchain was made after it was turned on
   Turn(true);
   Check(get_pending().empty(), "restart: none for the toggle while a provider runs");
   Pick(FG::Provider::DlssG);
   Check(get_pending() == "provider", "restart: another one than runs needs one");
   Turn(false);
   Check(get_pending().empty(), "restart: not while it's off");

   // D3D's swapchains get a provider only as they are made
   const auto get_state = [] {
      FG::PublishWithoutProvider(true, false);
      return FG::GetRuntimeInfo().unavailable_reason;
   };
   FG::PublishRuntimeInfo({});
   Launch(FG::Provider::Auto);
   FG::OnCreateSwapchain();
   Check(!FG::IsRestartPending() && get_state().empty(), "D3D: a provider that didn't start isn't one that waits for a restart");
   Turn(false);
   FG::OnCreateSwapchain();
   Check(!FG::IsRestartPending() && get_state().empty(), "D3D: a swapchain made while it's off needs nothing");
   Turn(true);
   Check(FG::IsRestartPending() && get_state().contains("restart the game") && get_state().contains("next one"), "D3D: turned on after it, the status says that it waits for the next one or a restart");
   Check(!Settings::IsRestartPending(toggle) && !Settings::IsRestartPending(provider), "D3D: and no setting claims to differ from its launch");
   Check(FG::GetRuntimeInfo().has_depth && !FG::GetRuntimeInfo().has_motion_vectors, "D3D: the status has the frame's inputs");
   FG::PublishRuntimeInfo({.active_provider = FG::Type::FsrFg});
   Check(!FG::IsRestartPending(), "D3D: not while a provider runs");
   FG::PublishRuntimeInfo({});
   FG::OnCreateSwapchain();
   Check(!FG::IsRestartPending() && get_state().empty(), "D3D: the next swapchain ends the wait");
   Pick(FG::Provider::FsrFg);
   Check(get_state().contains("restart the game"), "D3D: another provider picked after it waits too");
   FG::OnCreateSwapchain();
   Check(FG::IsRestartPending() && get_state().empty(), "D3D: one that the next swapchain couldn't start isn't said to wait for it");

   // This build has XeSS-FG and FSR FG
   FG::PublishRuntimeInfo({});
   Launch(FG::Provider::Auto, false);
   world.settings[std::string(Display::Keys::OUTPUT_MODE.key)] = 2; // scRGB
   Check(get_reason("fg.scrgb-output").empty() && get_reason("fg.auto-scrgb").empty() && get_reason("fg.fsr-fg-scrgb").empty(), "scRGB: while it's off, any output and any provider can be picked");
   Check(get_reason("fg.scrgb").contains("XeSS-FG"), "scRGB: it can't be turned on, the reason names the provider that would run");
   Pick(FG::Provider::XeSSFG);
   Check(get_reason("fg.scrgb").contains("XeSS-FG"), "scRGB: nor with XeSS-FG");
   Pick(FG::Provider::DlssG); // This build doesn't have it, so nothing keeps the output from being scRGB
   Turn(true);
   Check(get_reason("fg.fsr-fg-scrgb").contains("FSR FG") && get_reason("fg.xess-fg-scrgb").contains("XeSS-FG"), "scRGB: while it's on, the provider that would run can't be picked");
   Pick(FG::Provider::Auto);
   Check(get_reason("fg.scrgb-output").contains("XeSS-FG"), "scRGB: nor the output");
   Check(get_reason("fg.scrgb").empty(), "scRGB: but it can be turned off");
   FG::PublishRuntimeInfo({.active_provider = FG::Type::FsrFg});
   Turn(false);
   Check(get_reason("fg.scrgb-output").contains("until the game restarts") && get_reason("fg.scrgb").empty(), "scRGB: turned off, a provider that still runs keeps the output, and can be turned on");
   FG::PublishRuntimeInfo({});

   Launch(FG::Provider::Auto);
   world.api = Api::D3D11;
   Check(get_reason("fg.d3d11-compatibility-mode").empty() && FG::IsSelected(), "D3D11: it can be turned on");
   world.compatibility_mode = true;
   Check(!get_reason("fg.d3d11-compatibility-mode").empty() && !get_reason("fg.provider-d3d11-compatibility-mode").empty() && !FG::IsSelected(), "D3D11: not in Compatibility Mode");
   world.compatibility_mode = false;
   world.api = Api::D3D12;
}

void TestSmaa()
{
   SMAA::SetEnabled(true);
   SMAA::RegisterResources();
   Check(world.resources.contains("smaa_velocity") && !world.resources.contains("smaa_t2x_a"), "SMAA: its velocity input has an entry without T2x");
}
} // namespace

// Of the rest of Core, as much as these need
namespace Luma {
void Log::Write(Level, std::string_view) {}

namespace Settings {
bool Register(std::span<const Setting> settings, Kind)
{
   world.descriptors.assign(settings.begin(), settings.end());
   return true;
}

std::optional<Value> GetValue(std::string_view key)
{
   const auto found = world.settings.find(key);
   return found != world.settings.end() ? std::optional(found->second) : std::nullopt;
}

bool IsEnabled()
{
   return true;
}

bool ChangedSinceLaunch(const Setting& setting)
{
   return GetValue(setting.key) != GetLaunchValue(setting.key);
}

std::optional<Value> GetLaunchValue(std::string_view key)
{
   const auto launched = world.launch_settings.find(key);
   return launched != world.launch_settings.end() ? std::optional(launched->second) : std::nullopt;
}

const Setting* Find(std::string_view key)
{
   const auto found = std::ranges::find(world.descriptors, key, &Setting::key);
   return found != world.descriptors.end() ? &*found : nullptr;
}

bool IsRestartPending(const Setting& setting)
{
   return setting.requires_restart && setting.requires_restart(setting);
}

void Storage::AddMigration(Migration migration)
{
   world.migration = migration;
}

void Compatibility::Register(std::span<const Rule> rules)
{
   world.rules.assign(rules.begin(), rules.end());
}
} // namespace Settings

bool Game::Registry::HasSupportedApi(ApiSet apis)
{
   return apis.Intersects({world.api});
}

bool Compatibility::HasNativeFg()
{
   return false;
}

bool Display::Swapchain::IsCompatibilityMode()
{
   return world.compatibility_mode;
}

uint32_t System::Display::GetRefreshRate(HWND)
{
   return 0;
}

namespace Resources::Database {
std::optional<uint32_t> Register(Entry entry)
{
   world.resources.insert(entry.name);
   return 0;
}
} // namespace Resources::Database

void Shaders::Files::AddCustom(const CustomShader&) {}

const SR::Options& SR::GetOptions()
{
   static const Options OPTIONS;
   return OPTIONS;
}

LowLatency::Mode LowLatency::GetMode()
{
   return Mode::On;
}

bool FG::MigrateSettings() // SettingsStorageTest has it
{
   return false;
}

} // namespace Luma

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   FG::SetOptions({.enable = true});
   FG::Register();
   TestSettings();
   TestSmaa();
   std::printf("%d failed\n", failures);
   return failures;
}
