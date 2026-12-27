// What becomes of providers that refuse a draw, over a time the test chooses, and Luma's XeSS on Vulkan with a fake of its library (FakeXess.cpp).
// No Vulkan call is made, so it needs no GPU lock. Exit code: the failures.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <format>
#include <functional>
#include <latch>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "Effects/SuperResolution/D3D11/D3D11InteropRefusal.hpp"
#include "Effects/SuperResolution/D3DRequest.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanRequest.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanXeSS.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"
#include "System/Paths.hpp"

using namespace Luma;
using namespace Effects::SR::Vulkan;
namespace SR = Effects::SR;
using Resources::Database::Vulkan::Image;

namespace {
int failures = 0;
std::vector<std::string> errors; // Luma's log
void* handle_object = nullptr;
void* instance_object = &instance_object;
int queue_object = 0;
const VkDevice device = reinterpret_cast<VkDevice>(&handle_object);
const VkCommandBuffer command_buffer = reinterpret_cast<VkCommandBuffer>(&handle_object);
const VkQueue queue = reinterpret_cast<VkQueue>(&queue_object);

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

// A function of FakeXess.cpp's own
int CallFake(const char* name)
{
   return reinterpret_cast<int (*)()>(GetProcAddress(GetModuleHandleW(L"libxess.dll"), name))();
}
} // namespace

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   if (level == Level::Error)
      errors.emplace_back(message);
}

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view, std::wstring_view, std::wstring_view)
{
   return std::filesystem::current_path();
}

namespace Hooks {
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

// As if every command buffer was submitted at once: FirstUseTest.cpp has those that aren't
Tracking::Vulkan::CommandBuffer* Tracking::Vulkan::FindCommandBuffer(const Hooks::Vulkan::DeviceDispatch&, VkCommandBuffer)
{
   return nullptr;
}

std::shared_ptr<Tracking::Vulkan::FirstUse> Tracking::Vulkan::AddFirstUse(VkCommandBuffer)
{
   auto added = std::make_shared<FirstUse>();
   added->state = FirstUse::State::Submitted;
   return added;
}
} // namespace Luma

using namespace std::chrono_literals;

template <typename Request>
void TestRefusals()
{
   using Refusals = SR::Refusals<Request>;
   constexpr auto DELAY = Refusals::FIRST_DELAY;
   const typename Refusals::Time start = std::chrono::steady_clock::now();
   Request first, second;
   first.settings.output_width = 1280;
   second = first;
   second.inputs[5].size = {1280, 720};
   {
      Refusals refusals;
      Check(refusals.CanAsk(first, start, false) && refusals.GetReason().empty(), "a provider is asked first");
      Check(refusals.Refuse(first, {"no format"}, start, false), "what can't heal is refused at once");
      refusals.EndFrame(start, false);
      Check(refusals.GetReason() == "no format" && !refusals.CanAsk(first, start + 1s, false), "not every frame after it failed");
      Check(refusals.GetRetrySeconds(start + 1s) == 29, "says when it's asked again");
      refusals.EndFrame(start + 100 * DELAY, true);
      Check(!refusals.GetReason().empty() && !refusals.CanAsk(first, start + 100 * DELAY, true), "never by time while another runs");
      refusals.EndFrame(start + DELAY, false);
      Check(refusals.GetReason().empty() && refusals.CanAsk(first, start + DELAY, false), "but later when nothing runs");
      refusals.Refuse(first, {"no format"}, start + DELAY, false);
      refusals.EndFrame(start + 2 * DELAY, false);
      Check(!refusals.GetReason().empty() && refusals.CanAsk(first, start + 3 * DELAY, false), "and after twice as long the next time");
      refusals.Accept(first);
      refusals.EndFrame(start + 3 * DELAY, false);
      refusals.Refuse(first, {"no format"}, start + 3 * DELAY, false);
      Check(refusals.CanAsk(first, start + 4 * DELAY, false), "a draw that worked makes it start over");
   }
   {
      Refusals refusals;
      const auto fail = [&](bool another_runs) { return refusals.Refuse(first, {"no memory", true}, start, another_runs); };
      Check(!fail(false) && !fail(false) && refusals.GetReason().empty(), "what can heal isn't a refusal yet");
      refusals.Accept(first);
      Check(!fail(false) && !fail(false) && fail(false) && !refusals.GetReason().empty(), "only when it doesn't, some draws in a row");
      Check(Refusals().Refuse(first, {"no memory", true}, start, true), "a try beside another one is only one");
   }
   {
      Refusals refusals;
      refusals.Refuse(first, {"the first"}, start, false);
      refusals.EndFrame(start, true);
      Check(!refusals.CanAsk(second, start + 1s, true) && refusals.CanAsk(second, start + DELAY, true), "another draw is worth a try, after a while");
      Check(refusals.CanAsk(second, start + 1s, false), "or at once when nothing runs");
      refusals.Forget();
      Check(refusals.CanAsk(first, start + 1s, true) && !refusals.GetReason().empty(), "and after a change of the user's, with its reason until then");
   }
   {
      Refusals refusals;
      refusals.Refuse(first, {"the first"}, start, false);
      refusals.Refuse(second, {"the second"}, start, false);
      Check(!refusals.CanAsk(first, start, false) && refusals.GetReason() == "the first" && !refusals.CanAsk(second, start, false) && refusals.GetReason() == "the second",
         "two draws are each refused for their own reason");
      refusals.Accept(second);
      refusals.CanAsk(first, start, false);
      refusals.EndFrame(start, false);
      Check(refusals.GetReason().empty(), "a frame with one draw that works keeps the provider");
      for (uint32_t i = 0; i < 100; i++)
      {
         second.settings.render_width = i;
         refusals.Refuse(second, {"another size"}, start, false);
      }
      second.settings.render_width = 1000;
      Check(!refusals.CanAsk(second, start, false), "a game that changes something every frame doesn't have it made every frame");
   }
}

// A game with one draw a frame, and what each provider answers to it
template <typename Request>
struct FakeGame
{
   using Answer = std::function<SR::Attempt()>;

   SR::Fallback<Request> fallback{"API"};
   SR::Record record;
   SR::Selection selection = {.provider = SR::Provider::Auto};
   Math::uint2 output = {1280, 720};
   Request request;
   typename SR::Fallback<Request>::Time now = std::chrono::steady_clock::now();
   std::array<Answer, SR::TYPE_COUNT> answers;
   std::array<int, SR::TYPE_COUNT> asked = {}, resets = {};
   bool in_helper = false;
   bool prepares = false; // The helper has one at a time prepared, at the first draw that asks for it
   SR::Type prepared = SR::Type::None;

   FakeGame()
   {
      for (SR::Capabilities& capabilities : record.capabilities)
         capabilities.supported = true;
      for (Answer& answer : answers)
         answer = [] { return SR::Attempt{.drew = true}; };
      Present();
   }

   void Present()
   {
      now += 16ms;
      fallback.Update(record, output, selection, now);
      for (size_t i = 0; prepares && i < SR::TYPE_COUNT; i++)
         record.capabilities[i].prepared = !IsInHelper(SR::Type(i)) || SR::Type(i) == prepared;
      // As SR::UpdateAtPresent
      if (const SR::Type next = SR::ResolveActiveProvider(selection.provider, record.capabilities); std::exchange(record.active_provider, next) != next)
         record.force_reset = true;
   }

   bool IsInHelper(SR::Type type) const { return in_helper && type != SR::Type::LumaTaa; }

   // As UpdatePreparation of the APIs
   void Prepare()
   {
      const auto is_in_helper = [&](SR::Type type) { return IsInHelper(type); };
      if (const SR::Type wanted = fallback.FindToPrepare(record, request, now, is_in_helper); wanted != SR::Type::None)
      {
         prepared = wanted;
         fallback.OnPrepared(record, wanted, request, true, now, is_in_helper);
      }
      record.active_provider = SR::ResolveActiveProvider(selection.provider, record.capabilities);
   }

   // The provider whose image is shown, None when the game's own is
   SR::Type Frame()
   {
      if (prepares)
         Prepare();
      SR::Type shown = SR::Type::None;
      const bool drew = fallback.Draw(
         record, request, now, [&](SR::Type type) { return IsInHelper(type); },
         [&](SR::Record& drawn, SR::Purpose) {
            const size_t type = size_t(drawn.active_provider);
            asked[type]++;
            const SR::Attempt attempt = answers[type]();
            if (attempt.drew)
            {
               // As SR::FinishDraw
               resets[type] += std::exchange(drawn.force_reset, false);
               shown = drawn.active_provider;
            }
            return attempt;
         });
      Present();
      return drew ? shown : SR::Type::None;
   }

   SR::Type Frames(int count)
   {
      SR::Type shown = SR::Type::None;
      for (int i = 0; i < count; i++)
         shown = Frame();
      return shown;
   }

   int& GetAsked(SR::Type type) { return asked[size_t(type)]; }

   int& GetResets(SR::Type type) { return resets[size_t(type)]; }

   Answer& GetAnswer(SR::Type type) { return answers[size_t(type)]; }

   SR::RuntimeInfo GetInfo() const { return {.provider = selection.provider, .active_provider = record.active_provider, .backends = record.capabilities}; }
};

SR::Attempt Fail(bool can_heal = false)
{
   return {.refusal = SR::Refusal{"it broke", can_heal}};
}

template <typename Request>
void TestFallback()
{
   using FakeGame = ::FakeGame<Request>;
   using enum SR::Type;
   constexpr std::array ORDER = {Dlss, Fsr4, XeSS, Fsr3, LumaTaa};
   constexpr std::array CHOICES = {SR::Provider::Dlss, SR::Provider::Fsr4, SR::Provider::XeSS, SR::Provider::Fsr3, SR::Provider::LumaTaa};
   for (size_t i = 0; i < ORDER.size(); i++)
   {
      const SR::Type chosen = ORDER[i], next = chosen == Dlss ? Fsr4 : Dlss;
      const auto check = [&](bool passed, std::string_view what) { Check(passed, std::format("{}: {}", SR::GetTypeName(chosen), what).c_str()); };
      FakeGame game;
      game.selection.provider = CHOICES[i];
      game.Present();
      game.GetAnswer(chosen) = [] { return Fail(); };
      errors.clear();
      check(game.Frame() == None && game.Frame() == next, "not made at first, the next one runs a frame later");
      const SR::RuntimeInfo info = game.GetInfo();
      check(game.selection.provider == CHOICES[i] && SR::GetRefusal(info) == std::format("{} doesn't run: it broke", SR::GetTypeName(chosen)) && SR::GetRetry(info).contains("after 30 s"),
         "the choice stays, and the user is told why and when");
      check(errors.size() == 1 && errors[0].contains(SR::GetTypeName(chosen)), "one line in the log");

      // Time alone does nothing
      game.now += 1h;
      check(game.Frames(100) == next && game.GetAsked(chosen) == 1 && game.GetResets(next) == 1, "no try by time, and no reset of the other");

      // A change of what the game draws, or of the output: tried once, unseen
      game.request.settings.render_width = 1000;
      check(game.Frame() == next && game.GetAsked(chosen) == 2 && game.GetResets(next) == 1 && !game.record.force_reset, "a try that fails is unseen");
      game.request.settings.render_width = 1001;
      check(game.Frames(100) == next && game.GetAsked(chosen) == 2, "the next one waits, though the draw changes");
      game.output = {1920, 1080};
      game.Present();
      check(game.Frames(100) == next && game.GetAsked(chosen) == 3 && game.GetResets(next) == 1, "another output is tried at once, and once");
      check(errors.size() == 1, "still one line in the log");

      // Something isn't ready at the try: it goes on
      game.selection.dlss_preset++;
      game.Present();
      int waits = 5;
      game.GetAnswer(chosen) = [&] { return SR::Attempt{.drew = waits-- <= 0}; };
      check(game.Frames(5) == next && game.record.active_provider == next, "a try that isn't ready changes nothing");
      check(game.Frame() == chosen && game.GetResets(chosen) == 1 && game.GetResets(next) == 1 && SR::GetRefusal(game.GetInfo()).empty(),
         "a setting that changes gives it back, at the draw that works, with one reset");
      const int asked = game.GetAsked(next);
      check(game.Frames(100) == chosen && game.GetAsked(next) == asked && game.GetResets(chosen) == 1, "and it stays");

      // At a later draw
      game.GetAnswer(chosen) = [] { return Fail(true); };
      check(game.Frames(2) == None && game.record.active_provider == chosen, "an error that can heal keeps it");
      game.GetAnswer(chosen) = [] { return SR::Attempt{.drew = true}; };
      check(game.Frames(10) == chosen && game.GetResets(chosen) == 2 && game.GetAsked(next) == asked, "and it did heal");
      game.GetAnswer(chosen) = [] { return Fail(true); };
      check(game.Frames(3) == None && game.Frame() == next, "one that doesn't gives the draw to the next one");
      game.GetAnswer(chosen) = [] { return SR::Attempt{.drew = true}; };
      game.selection.provider = SR::Provider::None;
      check(game.Frames(2) == None, "off is off");
      game.selection.provider = CHOICES[i];
      game.Present();
      check(game.record.active_provider == chosen && game.Frame() == chosen, "picked again, it's there at once");
   }

   {
      FakeGame game;
      for (typename FakeGame::Answer& answer : game.answers)
         answer = [] { return Fail(); };
      errors.clear();
      Check(game.Frames(100) == None && game.record.active_provider == None, "all fail: it ends with none");
      Check(game.asked == std::array<int, SR::TYPE_COUNT>{1, 1, 1, 1, 1} && errors.size() == ORDER.size(), "all fail: each is asked once, with a line each");
      game.now += 31s;
      game.Frames(100);
      Check(game.asked == std::array<int, SR::TYPE_COUNT>{2, 2, 2, 2, 2} && errors.size() == ORDER.size(), "all fail: once again after a while");
      game.now += 31s;
      game.Frames(100);
      Check(game.asked == std::array<int, SR::TYPE_COUNT>{2, 2, 2, 2, 2}, "all fail: and then after longer");
      for (uint32_t i = 0; i < 1000; i++)
      {
         game.request.settings.render_width = 100 + i;
         game.Frame();
      }
      Check(std::ranges::max(game.asked) < 40, "all fail: not at each draw of a game that always changes");
   }

   for (const bool heals : {true, false})
   {
      // Of the draw: an image without a layout yet, a pass that can't be left
      FakeGame game;
      const auto fail = [&] { return SR::Attempt{.refusal = SR::Refusal{"the draw", heals}, .is_provider = false}; };
      game.GetAnswer(Dlss) = fail;
      errors.clear();
      game.Frames(10);
      Check(game.record.active_provider == None && game.GetAsked(Fsr4) == 0 && errors.size() == 1, "what no provider can help isn't tried with the others");
      game.GetAnswer(Dlss) = [] { return SR::Attempt{.drew = true}; };
      game.request.settings.render_width = 2;
      Check(game.Frame() == None && game.Frame() == Dlss, "and the same provider goes on when the draw is another");
   }

   {
      // Not ready, for a long time
      FakeGame game;
      game.GetAnswer(Dlss) = [] { return SR::Attempt(); };
      game.Frames(1000);
      Check(game.record.active_provider == Dlss && game.GetAsked(Fsr4) == 0, "what isn't ready yet is waited for");
   }

   {
      // Two draws that take turns, of which the provider only takes one
      FakeGame game;
      int turn = 0, switches = 0;
      game.GetAnswer(Dlss) = [&] { return turn % 2 ? Fail() : SR::Attempt{.drew = true}; };
      SR::Type last = None;
      for (; turn < 60 * 600; turn++)
      {
         game.request.settings.render_width = 1 + turn % 2;
         game.Frame();
         switches += std::exchange(last, game.record.active_provider) != game.record.active_provider;
      }
      Check(switches < 14, "two draws that take turns don't switch the provider all the time");
   }

   {
      // Its answer comes later (the helper of a 32 bit game)
      FakeGame game;
      game.in_helper = true;
      const auto answer = [&](SR::Type type, bool drew) {
         if (drew)
            game.fallback.Accept(type, game.request);
         else
            game.fallback.Refuse(game.record, type, game.request, {"the helper", true}, game.now);
      };
      for (int i = 0; i < 3; i++)
      {
         game.Frame();
         answer(Dlss, false);
      }
      game.Present();
      Check(game.record.active_provider == Fsr4 && game.Frame() == Fsr4, "helper: the next one runs");
      const int resets = game.GetResets(Fsr4);
      game.selection.dlss_preset = 1;
      game.Present();
      Check(game.Frame() == Fsr4 && game.GetAsked(Dlss) == 4 && game.record.active_provider == Fsr4, "helper: asked, and the other one still draws over it");
      Check(game.Frames(10) == Fsr4 && game.GetAsked(Dlss) == 4, "helper: once, until it answers");
      answer(Dlss, false);
      Check(game.Frames(10) == Fsr4 && game.GetResets(Fsr4) == resets && !game.record.force_reset, "helper: a no is unseen");
      game.selection.dlss_preset = 2;
      game.Present();
      game.Frame();
      answer(Dlss, true);
      game.Present();
      Check(game.Frame() == Dlss, "helper: a yes gives it the next frame");
   }

   for (const SR::Provider choice : {SR::Provider::LumaTaa, SR::Provider::Fsr3})
   {
      // The choice refuses one draw, then comes one that no provider can do, for which the helper prepares the next one
      const SR::Type chosen = choice == SR::Provider::LumaTaa ? LumaTaa : Fsr3;
      FakeGame game;
      game.in_helper = game.prepares = true;
      game.selection.provider = choice;
      game.Present();
      const Request usual = game.request;
      Check(game.Frames(2) == chosen, "helper: the choice runs");
      game.GetAnswer(chosen) = [] { return Fail(); };
      game.request.settings.output_width = 320;
      game.Frame();
      for (typename FakeGame::Answer& answer : game.answers)
         answer = [] { return SR::Attempt{.refusal = SR::Refusal{"the draw"}, .is_provider = false}; };
      game.request.settings.output_width = 321;
      game.Frames(4);
      Check(game.record.active_provider == None, "helper: none runs what no provider can do");
      for (typename FakeGame::Answer& answer : game.answers)
         answer = [] { return SR::Attempt{.drew = true}; };
      game.request = usual;
      Check(game.Frames(3) == chosen && SR::GetRefusal(game.GetInfo()).empty(), std::format("helper: {} runs again after it, not the one that was prepared", SR::GetTypeName(chosen)).c_str());
   }
}

void TestUnavailable()
{
   FakeGame<SR::D3D::Request> game;
   game.selection.provider = SR::Provider::Dlss;
   SR::Capabilities& dlss = game.record.capabilities[size_t(SR::Type::Dlss)];
   dlss.supported = false;
   Check(game.Frames(2) == SR::Type::Fsr4 && SR::GetRefusal(game.GetInfo()).empty(), "a choice that isn't known yet: the next one runs");
   dlss.initialized = true;
   Check(game.Frame() == SR::Type::Fsr4 && SR::GetRefusal(game.GetInfo()) == "DLSS isn't available (see Luma.log)" && SR::GetRetry(game.GetInfo()).empty(), "one that isn't available: the user is told");
   SR::RuntimeInfo info = game.GetInfo();
   info.backends[size_t(SR::Type::Dlss)].refusal = "the helper starts";
   Check(SR::GetRefusal(info) == "DLSS isn't available: the helper starts", "and why");
}

void TestInterop()
{
   Display::D3D11::D3D12Interop::Context interop;
   std::optional<SR::Refusal> refusal = SR::D3D11::GetInteropRefusal(interop);
   Check(refusal && refusal->can_heal, "D3D11 through D3D12: a step that fails can heal");
   interop.waits_for_shader = true;
   Check(!SR::D3D11::GetInteropRefusal(interop), "a shader that still compiles is no failure");
   interop.poisoned = true;
   refusal = SR::D3D11::GetInteropRefusal(interop);
   Check(refusal && !refusal->can_heal, "a D3D12 device that is lost can't heal");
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

// Two that use the same library, as D3D's providers and frame generation do
void TestIgnoredModules()
{
   namespace Scope = Hooks::Scope;
   HMODULE const module = GetModuleHandleW(L"libxess.dll");
   const void* const caller = GetProcAddress(module, "xessVKInit");
   Check(!Scope::IsIgnoredCaller(caller), "a library Luma doesn't use calls as the game");
   {
      XeSS::State state;
      Check(XeSS::Init(state, device) && Scope::IsIgnoredCaller(caller), "XeSS: its library's calls aren't the game's");
      Scope::AddIgnoredModule(module);
      XeSS::Deinit(state);
      Check(Scope::IsIgnoredCaller(caller), "XeSS: nor after one of its two users let it go");
      Scope::RemoveIgnoredModule(module);
      Check(!Scope::IsIgnoredCaller(caller), "XeSS: until nothing uses it");
   }
   Scope::AddIgnoredModule(module);
   Scope::AddIgnoredModule(module);
   Scope::OnModuleUnloaded(module);
   Check(!Scope::IsIgnoredCaller(caller), "an unloaded library has no users left, what is loaded there next isn't it");
   Scope::AddIgnoredModule(module);
   Scope::RemoveIgnoredModule(module);
   Scope::RemoveIgnoredModule(module);
   Check(!Scope::IsIgnoredCaller(caller), "and the next one's are counted anew");
}

std::atomic<int> queue_users = 0;
std::atomic<bool> overlapped = false;
std::latch* submitting = nullptr;

// Long enough for the game's thread to come in, if nothing keeps it out
void SubmitForXess()
{
   const Hooks::Vulkan::QueueCall call(*Hooks::Vulkan::FindDevice(device), queue);
   queue_users++;
   submitting->arrive_and_wait();
   Sleep(100);
   queue_users--;
}

// Its init submits on the game's queue, where another thread of the game submits or presents
void TestXessQueue()
{
   using Hooks::Vulkan::QueueCall;
   using SetSubmit = void (*)(void (*)());
   const auto set_submit = reinterpret_cast<SetSubmit>(GetProcAddress(GetModuleHandleW(L"libxess.dll"), "TestSetSubmit"));
   Image image = {.image = VkImage(uintptr_t(1)), .extent = {1, 1, 1}};
   const Effects::SR::DrawInputs<Image> inputs = {&image, &image, &image, &image, &image};
   for (const auto& [kind, name] : {std::pair(QueueCall::Kind::Call, "XeSS: a submission of the game's waits for the one of its init"), std::pair(QueueCall::Kind::Present, "XeSS: so does a present")})
   {
      XeSS::State state;
      XeSS::Init(state, device);
      XeSS::UpdateSettings(state, command_buffer, {.output_width = 1280, .output_height = 720, .render_width = 640, .render_height = 360});
      overlapped = false;
      std::latch latch(2);
      submitting = &latch;
      set_submit(&SubmitForXess);
      std::thread game([&] {
         latch.arrive_and_wait();
         const QueueCall call(*Hooks::Vulkan::FindDevice(device), queue, kind);
         overlapped = queue_users != 0;
      });
      const bool drawn = XeSS::Evaluate(state, command_buffer, inputs, {});
      game.join();
      set_submit(nullptr);
      Check(drawn && !overlapped, name);
   }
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
   Check(!draw() && state.refusal && !state.refusal->can_heal && state.refusal->reason.starts_with("its init failed"), "XeSS: says why it refuses the mask");
   inputs.bias_mask = nullptr;
   Check(draw() && !state.refusal, "XeSS: draws again once there's no mask");
   Check(draw() && CallFake("TestGetInits") == 3, "XeSS: isn't made again for the same");
}

// It's no provider's fault, and nothing of it is logged
void TestLostDevice()
{
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   FakeGame<Request> game;
   game.selection.provider = SR::Provider::Dlss;
   game.Present();
   game.GetAnswer(SR::Type::Dlss) = [&] { return SR::Attempt{.refusal = GetRefusal(*dispatch, SR::Refusal{"it broke"})}; };
   errors.clear();
   dispatch->is_lost = true;
   Check(game.Frames(10) == SR::Type::None && game.record.active_provider == SR::Type::Dlss && game.GetAsked(SR::Type::Fsr4) == 0 && errors.empty(), "a device that is lost is no provider's fault");
   dispatch->is_lost = false;
   Check(game.Frames(3) == SR::Type::Fsr4 && errors.size() == 1, "the same without that is");
}

PFN_vkVoidFunction VKAPI_CALL FindNoFunction(VkDevice, const char*)
{
   return nullptr;
}

int main()
{
   handle_object = &handle_object;
   const VkInstance instance = reinterpret_cast<VkInstance>(&instance_object);
   Hooks::Vulkan::RegisterInstance(instance, [](VkInstance, const char*) -> PFN_vkVoidFunction { return nullptr; }, VK_API_VERSION_1_1, nullptr);
   Hooks::Vulkan::RegisterDevice(device, VK_NULL_HANDLE, instance, [](VkInstance, const char*) -> PFN_vkVoidFunction { return nullptr; }, &FindNoFunction, 0, {.queue_families = {0}});
   static int luma_queue_object;
   const VkQueue luma_queue = reinterpret_cast<VkQueue>(&luma_queue_object);
   Hooks::Vulkan::RecordQueueFamily(luma_queue, 0);
   Check(Hooks::Vulkan::FindQueueFamily(luma_queue) == 0 && !Hooks::Vulkan::FindDevice(device)->graphics_queue, "queues: one of Luma's isn't taken for the game's");
   Hooks::Vulkan::RecordDeviceQueue(device, 0, queue);
   Check(Hooks::Vulkan::FindDevice(device)->graphics_queue == queue, "queues: the game's is");
   std::printf("Vulkan\n");
   TestRefusals<Request>();
   TestFallback<Request>();
   TestLostDevice();
   std::printf("D3D11 and D3D12\n");
   TestRefusals<SR::D3D::Request>();
   TestFallback<SR::D3D::Request>();
   TestUnavailable();
   TestInterop();
   LoadLibraryW(L"libxess.dll"); // Its counts are for the whole test
   TestXessThreads();
   TestIgnoredModules();
   TestXess();
   TestXessQueue();
   std::printf("%d failures\n", failures);
   return failures;
}
