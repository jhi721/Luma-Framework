// What becomes of a provider that refuses a draw, over a time the test chooses, and Luma's XeSS on Vulkan with a fake of its library (FakeXess.cpp).
// No Vulkan call is made, so it needs no GPU lock. Exit code: the failures.

#include <cstdio>
#include <future>
#include <latch>
#include <set>
#include <thread>

#include "Effects/SuperResolution/Vulkan/VulkanRefusals.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanXeSS.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"
#include "System/Paths.hpp"

using namespace Luma;
using namespace Effects::SR::Vulkan;
using Resources::Database::Vulkan::Image;

namespace {
int failures = 0;
int handle_object = 0;
const VkDevice device = reinterpret_cast<VkDevice>(&handle_object);
const VkCommandBuffer command_buffer = reinterpret_cast<VkCommandBuffer>(&handle_object);

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

// As Luma's: a module is there once
std::mutex ignored_mutex;
std::set<void*> ignored;
std::promise<void>* removing = nullptr; // Told that a module is about to go
std::shared_future<void> loaded; // And waited for then, for a while

// A function of FakeXess.cpp's own
int CallFake(const char* name)
{
   return reinterpret_cast<int (*)()>(GetProcAddress(GetModuleHandleW(L"libxess.dll"), name))();
}
} // namespace

namespace Luma {
void Log::Write(Level, std::string_view) {}

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view, std::wstring_view, std::wstring_view)
{
   return std::filesystem::current_path();
}

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

void Scope::AddIgnoredModule(void* module)
{
   std::scoped_lock lock(ignored_mutex);
   ignored.insert(module);
}

void Scope::RemoveIgnoredModule(void* module)
{
   if (removing)
   {
      std::exchange(removing, nullptr)->set_value();
      loaded.wait_for(std::chrono::milliseconds(300));
   }
   std::scoped_lock lock(ignored_mutex);
   ignored.erase(module);
}

std::shared_ptr<Vulkan::DeviceDispatch> Vulkan::FindDevice(const void*)
{
   static const auto dispatch = std::make_shared<DeviceDispatch>();
   return dispatch;
}

std::shared_ptr<Vulkan::InstanceDispatch> Vulkan::FindInstance(const void*)
{
   static const auto dispatch = std::make_shared<InstanceDispatch>(InstanceDispatch{.api_version = VK_API_VERSION_1_1});
   return dispatch;
}

std::string Vulkan::FindMissingFeature(const DeviceCreation&, const void*)
{
   CallFake("TestReadFeatures");
   return {};
}
} // namespace Hooks

void Resources::Database::Vulkan::Reference(VkCommandBuffer, std::shared_ptr<const void>) {}

VkExtent3D Image::GetSize() const
{
   return extent;
}
} // namespace Luma

void TestRefusals()
{
   using namespace std::chrono_literals;
   constexpr auto DELAY = Refusals::FIRST_DELAY;
   const Refusals::Time start = std::chrono::steady_clock::now();
   Request first, second;
   first.settings.output_width = 1280;
   second = first;
   second.inputs[5].format = VK_FORMAT_R8_UNORM;
   {
      Refusals refusals;
      Check(refusals.CanAsk(first, start, false) && refusals.GetReason().empty(), "a provider is asked first");
      refusals.Refuse(first, {"no memory"}, start);
      refusals.EndFrame(start, false);
      Check(refusals.GetReason() == "no memory" && !refusals.CanAsk(first, start + 1s, false), "not every frame after it failed");
      refusals.EndFrame(start + DELAY, true);
      Check(refusals.GetReason().empty() && refusals.CanAsk(first, start + DELAY, true), "but later, though another runs");
      refusals.Refuse(first, {"no memory"}, start + DELAY);
      refusals.EndFrame(start + 2 * DELAY, true);
      Check(!refusals.GetReason().empty() && refusals.CanAsk(first, start + 3 * DELAY, true), "and after twice as long the next time");
      refusals.Accept(first);
      refusals.EndFrame(start + 3 * DELAY, false);
      refusals.Refuse(first, {"no memory"}, start + 3 * DELAY);
      Check(refusals.CanAsk(first, start + 4 * DELAY, false), "a draw that worked makes it start over");
   }
   {
      Refusals refusals;
      refusals.Refuse(first, {"several mips", true}, start);
      refusals.EndFrame(start + 100 * DELAY, true);
      Check(!refusals.GetReason().empty() && !refusals.CanAsk(first, start + 100 * DELAY, true), "what it can't take stays refused while another runs");
      refusals.EndFrame(start + DELAY, false);
      Check(refusals.GetReason().empty() && refusals.CanAsk(first, start + DELAY, false), "and is asked again when nothing does");
   }
   {
      Refusals refusals;
      refusals.Refuse(first, {"the first"}, start);
      refusals.EndFrame(start, true);
      Check(refusals.CanAsk(second, start, true), "a draw with other images is asked for at once");
      refusals.Allow();
      refusals.EndFrame(start, true);
      Check(refusals.GetReason().empty() && !refusals.CanAsk(first, start, true), "which gives the provider back, and the first draw stays refused");
      refusals.Refuse(second, {"the second"}, start);
      Check(!refusals.CanAsk(first, start, true) && refusals.GetReason() == "the first" && !refusals.CanAsk(second, start, true) && refusals.GetReason() == "the second",
         "two draws are each refused for their own reason");
      refusals.Accept(second);
      refusals.CanAsk(first, start, true);
      refusals.EndFrame(start, true);
      Check(refusals.GetReason().empty(), "a frame with one draw that works keeps the provider");
      for (uint32_t i = 0; i < 100; i++)
      {
         second.settings.render_width = i;
         refusals.Refuse(second, {"another size"}, start);
      }
      Check(refusals.CanAsk(first, start, true) && !refusals.CanAsk(second, start, true), "only the last ones are kept");
   }
}

// It says that it isn't thread safe
void TestXessThreads()
{
   std::latch latch(2);
   const auto run = [&] {
      XeSS::State state;
      latch.arrive_and_wait();
      Check(XeSS::Init(state, device), "XeSS: starts");
      XeSS::Deinit(state);
   };
   std::thread other(run);
   run();
   other.join();
   Check(CallFake("TestGetOverlaps") == 0, "XeSS: two devices that start it at once don't call it together");
}

// The last one that uses the library lets it go while another device loads it
void TestXessReload()
{
   XeSS::State first, second;
   Check(XeSS::Init(first, device) && !ignored.empty(), "XeSS: its library's calls aren't the game's");
   std::promise<void> removes, loads;
   removing = &removes;
   loaded = loads.get_future().share();
   std::thread other([&] { XeSS::Deinit(first); });
   removes.get_future().wait_for(std::chrono::seconds(5));
   const bool starts = XeSS::Init(second, device);
   loads.set_value();
   other.join();
   Check(starts && !ignored.empty(), "XeSS: nor after another device let it go meanwhile");
   XeSS::Deinit(second);
   Check(ignored.empty(), "XeSS: until nothing uses it");
}

void TestXess()
{
   XeSS::State state;
   Check(XeSS::Init(state, device), "XeSS: starts");
   Image image = {.image = VkImage(uintptr_t(1)), .extent = {1, 1, 1}};
   Effects::SR::DrawInputs<Image> inputs = {&image, &image, &image, &image, &image};
   const Effects::SR::SettingsData settings = {.output_width = 1280, .output_height = 720, .render_width = 640, .render_height = 360};
   const auto draw = [&] {
      state.refusal.reset();
      return XeSS::UpdateSettings(state, command_buffer, settings) && XeSS::Evaluate(state, command_buffer, inputs, {});
   };
   Check(draw() && !state.refusal, "XeSS: draws");
   inputs.bias_mask = &image;
   Check(!draw() && state.refusal && !state.refusal->lasting && state.refusal->reason.starts_with("its init failed"), "XeSS: says why it refuses the mask");
   inputs.bias_mask = nullptr;
   Check(draw() && !state.refusal, "XeSS: draws again once there's no mask");
   Check(draw() && CallFake("TestGetInits") == 3, "XeSS: isn't made again for the same");
}

int main()
{
   TestRefusals();
   LoadLibraryW(L"libxess.dll"); // Its counts are for the whole test
   TestXessThreads();
   TestXessReload();
   TestXess();
   std::printf("%d failures\n", failures);
   return failures;
}
