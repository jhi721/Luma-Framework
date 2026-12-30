// What Luma's upscalers make for a draw, when the game drops the command buffer that sets it up, or submits it late: DLSS, FSR 3 and XeSS on fakes of
// their libraries, with Luma's own tracking of the command buffers. The "GPU" here knows what was set up by the command buffers that got to it.
// No Vulkan call is made, so it needs no GPU lock. Exit code: the failures.

#include <array>
#include <cstdio>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "Effects/SuperResolution/DlssCommon.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanDlss.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanFfxFsr.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxApi.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanSuperResolution.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanXeSS.hpp"
#include "Hooks/Vulkan/VulkanRequirements.hpp"
#include "Log/Log.hpp"
#include "Shaders/Vulkan/VulkanShaderObjects.hpp"
#include "System/Paths.hpp"
#include "Tracking/Vulkan/VulkanCommands.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"

using namespace Luma;
using namespace Effects::SR;
using namespace Effects::SR::Vulkan;
namespace Vk = Tracking::Vulkan;
using Resources::Database::Vulkan::Image;

namespace {
int failures = 0;
void* handle_object = nullptr;
std::array<void*, 4> instance_objects;
std::array<void*, 4> command_buffer_objects;
const VkDevice device = reinterpret_cast<VkDevice>(&handle_object);
const VkCommandPool POOL = VkCommandPool(uintptr_t(1));

void Check(bool passed, const std::string& name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name.c_str());
   failures += passed ? 0 : 1;
}

struct Command
{
   const void* made = nullptr;
   bool sets_up = false;
};

struct Gpu
{
   std::mutex mutex;
   std::map<VkCommandBuffer, std::vector<Command>> recorded;
   std::set<const void*> known; // By the libraries, which recorded their setup
   std::set<const void*> set_up; // By a command buffer that ran
   int made = 0;
   int released = 0; // By NGX
   int faults = 0; // Reads of what nothing wrote
   bool reset = false; // The last draw's
   bool fails = false; // The next execution
};

Gpu gpu;

const Hooks::Vulkan::DeviceDispatch& GetDispatch()
{
   static const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   return *dispatch;
}

VkCommandBuffer GetCommandBuffer(size_t index)
{
   return reinterpret_cast<VkCommandBuffer>(&command_buffer_objects[index]);
}

void RecordCommand(const void* made, VkCommandBuffer command_buffer, bool sets_up)
{
   gpu.recorded[command_buffer].push_back({made, sets_up});
   gpu.made += sets_up;
}

// FSR's and XeSS's executions: the first one sets the context up
bool Execute(void* context, VkCommandBuffer command_buffer, bool reset)
{
   std::scoped_lock lock(gpu.mutex);
   const bool is_first = gpu.known.insert(context).second;
   if (std::exchange(gpu.fails, false))
      return false;
   if (is_first)
      RecordCommand(context, command_buffer, true);
   RecordCommand(context, command_buffer, false);
   gpu.reset = reset;
   return true;
}

// ---- The game's calls, as Luma's hooks follow them ----

void Begin(VkCommandBuffer command_buffer)
{
   constexpr VkCommandBufferBeginInfo INFO = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   Vk::OnBegin(GetDispatch(), command_buffer, INFO);
   std::scoped_lock lock(gpu.mutex);
   gpu.recorded[command_buffer].clear();
}

void Allocate(size_t index, VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY)
{
   const VkCommandBuffer command_buffer = GetCommandBuffer(index);
   Vk::AddCommandBuffers(*GetDispatch().objects, {.commandPool = POOL, .level = level, .commandBufferCount = 1}, &command_buffer);
   Begin(command_buffer);
}

void ExecuteCommands(VkCommandBuffer primary, VkCommandBuffer secondary)
{
   Vk::OnExecuteCommands(GetDispatch(), primary, {&secondary, 1});
   std::scoped_lock lock(gpu.mutex);
   gpu.recorded[primary].append_range(std::vector(gpu.recorded[secondary]));
}

void Submit(VkCommandBuffer command_buffer)
{
   std::vector<std::shared_ptr<Vk::FirstUse>> first_uses;
   Vk::GetFirstUses(GetDispatch(), command_buffer, first_uses);
   {
      std::scoped_lock lock(gpu.mutex);
      for (const Command& command : gpu.recorded[command_buffer])
      {
         if (command.sets_up)
            gpu.set_up.insert(command.made);
         else
            gpu.faults += !gpu.set_up.contains(command.made);
      }
   }
   for (const std::shared_ptr<Vk::FirstUse>& first_use : first_uses)
      first_use->state = Vk::FirstUse::State::Submitted;
}
} // namespace

// ---- NGX, linked into the test ----

extern "C"
{
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_AllocateParameters(NVSDK_NGX_Parameter** out)
   {
      *out = reinterpret_cast<NVSDK_NGX_Parameter*>(&handle_object);
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_DestroyParameters(NVSDK_NGX_Parameter*)
   {
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_CreateFeature1(VkDevice, VkCommandBuffer command_buffer, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle** out)
   {
      *out = reinterpret_cast<NVSDK_NGX_Handle*>(new int);
      std::scoped_lock lock(gpu.mutex);
      RecordCommand(*out, command_buffer, true);
      return NVSDK_NGX_Result_Success;
   }

   // Never freed: a new one is never at the address of an old one
   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_ReleaseFeature(NVSDK_NGX_Handle*)
   {
      gpu.released++;
      return NVSDK_NGX_Result_Success;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_VULKAN_EvaluateFeature_C(VkCommandBuffer command_buffer, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback_C)
   {
      std::scoped_lock lock(gpu.mutex);
      if (std::exchange(gpu.fails, false))
         return NVSDK_NGX_Result_Fail;
      RecordCommand(handle, command_buffer, false);
      return NVSDK_NGX_Result_Success;
   }

   void NVSDK_CONV NVSDK_NGX_Parameter_SetUI(NVSDK_NGX_Parameter*, const char*, unsigned int) {}

   void NVSDK_CONV NVSDK_NGX_Parameter_SetF(NVSDK_NGX_Parameter*, const char*, float) {}

   void NVSDK_CONV NVSDK_NGX_Parameter_SetVoidPointer(NVSDK_NGX_Parameter*, const char*, void*) {}

   void NVSDK_CONV NVSDK_NGX_Parameter_SetI(NVSDK_NGX_Parameter*, const char* name, int value)
   {
      if (std::string_view(name) == NVSDK_NGX_Parameter_Reset)
         gpu.reset = value != 0;
   }

   NVSDK_NGX_Result NVSDK_CONV NVSDK_NGX_Parameter_GetI(NVSDK_NGX_Parameter*, const char*, int*)
   {
      return NVSDK_NGX_Result_Success;
   }
}

// ---- What isn't linked of Luma ----

namespace Luma {
void Log::Write(Level, std::string_view) {}

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view, std::wstring_view, std::wstring_view)
{
   return std::filesystem::current_path();
}

std::string Hooks::Vulkan::FindMissingFeature(const DeviceCreation&, const void*)
{
   return {};
}

std::string Hooks::Vulkan::FindMissingFeature(const DeviceCreation&, uint8_t, std::span<const UpscalerFeature>)
{
   return {};
}

VkExtent3D Image::GetSize() const
{
   return extent;
}

void Resources::Database::Vulkan::Reference(VkCommandBuffer command_buffer, std::shared_ptr<const void> object)
{
   Vk::FindCommandBuffer(GetDispatch(), command_buffer)->kept.push_back(std::move(object));
}

void Shaders::Variants::Vulkan::ShaderObjects::Forget(const Hooks::Vulkan::DeviceDispatch&, VkCommandBuffer) {}

Math::uint2 Effects::SR::Vulkan::GetMipsAndLayers(const Hooks::Vulkan::DeviceDispatch&, const Image&)
{
   return {1, 1};
}

int DlssCommon::SelectPerfQualityMode(NVSDK_NGX_Parameter*, const SettingsData&)
{
   return 0;
}

Math::uint2 DlssCommon::GetCreateSize(const SettingsData& settings)
{
   return {settings.render_width, settings.render_height};
}

int DlssCommon::BuildCreateFlags(const SettingsData&)
{
   return 0;
}

void DlssCommon::ApplyRuntimeParams(NVSDK_NGX_Parameter*, const SettingsData&) {}

int DlssCommon::ComputeJitterPhases(const SettingsData& settings)
{
   return settings.ray_reconstruction ? 32 : 8;
}
} // namespace Luma

namespace {
// `Start` makes the state of a provider that works
template <typename State>
void TestProvider(const std::string& provider, State (*start)(), bool can_fail)
{
   Image image = {.image = VkImage(uintptr_t(1)), .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {1, 1, 1}, .range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   const DrawInputs<Image> inputs = {&image, &image, &image, &image, &image};
   constexpr size_t FIRST = 0, OTHER = 1, THIRD = 2, SECONDARY = 3;
   const VkCommandBuffer first = GetCommandBuffer(FIRST), other = GetCommandBuffer(OTHER), third = GetCommandBuffer(THIRD), secondary = GetCommandBuffer(SECONDARY);
   State state;
   const auto draw = [&](VkCommandBuffer command_buffer) {
      const SettingsData settings = {.output_width = 1280, .output_height = 720, .render_width = 640, .render_height = 360};
      return UpdateSettings(state, command_buffer, settings) && Evaluate(state, command_buffer, inputs, {});
   };
   // `made`: how many the libraries set up in the case
   const auto test = [&](const std::string& name, int made, const std::function<void()>& play) {
      Allocate(FIRST);
      Allocate(OTHER);
      Allocate(THIRD);
      Allocate(SECONDARY, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
      state = start();
      gpu.made = gpu.faults = 0;
      play();
      Check(gpu.faults == 0 && gpu.made == made, std::format("{}: {} ({} reads of what nothing wrote, {} set up)", provider, name, gpu.faults, gpu.made));
      ReleaseResources(state);
      Vk::RemovePoolCommandBuffers(*GetDispatch().objects, POOL);
   };
   const auto draw_and_submit = [&](VkCommandBuffer command_buffer) {
      Check(draw(command_buffer), provider + ": draws");
      Submit(command_buffer);
   };
   test("one for all frames", 1, [&] {
      draw_and_submit(first);
      Check(gpu.reset, provider + ": the first draw has no history");
      draw(other);
      draw(other);
      Check(!gpu.reset, provider + ": the next ones do");
      Submit(other);
      Begin(first);
      draw_and_submit(first);
      Check(!gpu.reset, provider + ": also after its first command buffer was recorded again");
   });
   test("another after the command buffer was begun again without a submit", 2, [&] {
      draw(first);
      Begin(first);
      draw_and_submit(first);
      Check(gpu.reset, provider + ": which has no history");
   });
   test("another after it was freed", 2, [&] {
      draw(first);
      Vk::RemoveCommandBuffers(*GetDispatch().objects, {&first, 1});
      draw_and_submit(other);
   });
   test("another after its pool was destroyed", 2, [&] {
      draw(first);
      Vk::RemovePoolCommandBuffers(*GetDispatch().objects, POOL);
      Allocate(OTHER);
      draw_and_submit(other);
   });
   test("another after it was only reset, which the tracking isn't told", 2, [&] {
      draw(first);
      draw_and_submit(other);
      draw_and_submit(third);
   });
   test("two draws on one command buffer share it", 1, [&] {
      draw(first);
      draw(first);
      Submit(first);
   });
   test("a secondary command buffer sets it up for its primary one", 1, [&] {
      draw(secondary);
      ExecuteCommands(first, secondary);
      draw(first);
      Submit(first);
      draw_and_submit(other);
   });
   test("another after a secondary one was never executed", 2, [&] {
      draw(secondary);
      Begin(secondary);
      draw_and_submit(other);
   });
   test("another after the primary one was begun again", 2, [&] {
      draw(secondary);
      ExecuteCommands(first, secondary);
      Begin(first);
      draw_and_submit(other);
   });
   test("the secondary one can still be executed then", 2, [&] {
      draw(secondary);
      ExecuteCommands(first, secondary);
      Begin(first);
      draw(other);
      ExecuteCommands(first, secondary);
      Submit(first);
      Submit(other);
   });
   test("its own for each command buffer until another thread submits the first", 2, [&] {
      draw(first);
      draw(other);
      std::thread([&] { Submit(first); }).join();
      draw_and_submit(third);
      Submit(other);
   });
   test("not one per frame when each is recorded before the last is submitted", 2, [&] {
      const std::array frames = {first, other, third};
      draw(frames[0]);
      for (size_t i = 1; i < 12; i++)
      {
         Begin(frames[i % 3]);
         draw(frames[i % 3]);
         Submit(frames[(i - 1) % 3]);
      }
      Submit(frames[11 % 3]);
   });
   if (!can_fail)
      return;
   test("another after its first execution failed", 1, [&] {
      gpu.fails = true;
      Check(!draw(first), provider + ": an execution that fails");
      Submit(first);
      draw_and_submit(other);
   });
}

// What Luma TAA's history goes by
void TestTracking()
{
   using enum Vk::FirstUse::State;
   const VkCommandBuffer command_buffer = GetCommandBuffer(0);
   Allocate(0);
   const auto dropped = Vk::AddFirstUse(command_buffer);
   Check(dropped->state == Recorded, "a first use waits for its submit");
   Begin(command_buffer);
   Check(dropped->state == Dropped, "and is dropped when its command buffer is begun again without one");
   const auto submitted = Vk::AddFirstUse(command_buffer);
   Submit(command_buffer);
   Begin(command_buffer);
   Check(submitted->state == Submitted, "a submitted one stays so");
   Check(dropped->state == Dropped, "and the submit isn't the dropped one's");
   const auto freed = Vk::AddFirstUse(command_buffer);
   Vk::RemovePoolCommandBuffers(*GetDispatch().objects, POOL);
   Check(freed->state == Dropped, "one goes with its pool");
}

Dlss::State StartDlss()
{
   Dlss::State state;
   state.capabilities.supported = true;
   state.device = device;
   return state;
}

// The frames of a game that lacks Ray Reconstruction's guides in some of them
void TestRayReconstruction()
{
   static constexpr uint32_t IDLE_FRAMES = 8;
   constexpr SettingsData PLAIN = {.output_width = 1280, .output_height = 720, .render_width = 640, .render_height = 360};
   constexpr SettingsData GUIDED = [] {
      SettingsData settings = PLAIN;
      settings.ray_reconstruction = true;
      return settings;
   }();
   Image image = {.image = VkImage(uintptr_t(1)), .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {1, 1, 1}, .range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   const DrawInputs<Image> inputs = {.output_color = &image,
      .source_color = &image,
      .motion_vectors = &image,
      .depth_buffer = &image,
      .diffuse_albedo = &image,
      .specular_albedo = &image,
      .normals_roughness = &image,
      .specular_hit_distance = &image};
   const VkCommandBuffer command_buffer = GetCommandBuffer(0);
   Allocate(0);
   Dlss::State state = StartDlss();
   // What the libraries made and released since the last call
   const auto count = [] { return std::pair(std::exchange(gpu.made, 0), std::exchange(gpu.released, 0)); };
   using Counts = std::pair<int, int>;
   count();
   gpu.faults = 0;
   const auto draw = [&](const SettingsData& settings, uint32_t idle_frames = IDLE_FRAMES) {
      Begin(command_buffer);
      const bool drew = UpdateSettings(state, command_buffer, settings) && Evaluate(state, command_buffer, inputs, {});
      Submit(command_buffer);
      Dlss::ReleaseUnused(state, idle_frames);
      return drew;
   };

   bool drew = true, reset = true, has_phases = true;
   for (int i = 0; i < 20; i++)
   {
      const bool guided = i % 2 == 0;
      drew &= draw(guided ? GUIDED : PLAIN);
      reset &= gpu.reset;
      has_phases &= GetJitterPhases(state) == (guided ? 32 : 8);
   }
   Check(drew && count() == Counts(2, 0), "Ray Reconstruction: one feature for it and one for DLSS, though each frame has the other one");
   Check(reset, "Ray Reconstruction: neither goes on with a history that misses frames");
   Check(has_phases, "Ray Reconstruction: the jitter's phases are the draw's");
   draw(PLAIN);
   Check(!gpu.reset, "Ray Reconstruction: DLSS goes on with the last frame's");
   gpu.fails = true;
   Check(!draw(GUIDED) && draw(PLAIN) && !gpu.reset, "Ray Reconstruction: also after an evaluation of it that failed");
   draw(GUIDED);
   Check(gpu.reset, "Ray Reconstruction: it has no history then");
   draw(GUIDED);
   Check(!gpu.reset && count() == Counts(0, 0), "Ray Reconstruction: and has one in the next frame");

   SettingsData other_preset = GUIDED;
   other_preset.ray_reconstruction_preset = 5;
   draw(other_preset);
   Check(gpu.reset, "Ray Reconstruction: a new feature has no history");
   draw(PLAIN);
   Check(count() == Counts(1, 1), "Ray Reconstruction: its preset makes only its feature again");
   SettingsData other_size = PLAIN;
   other_size.render_width = 960;
   draw(other_size);
   draw(other_preset);
   Check(count() == Counts(1, 1), "Ray Reconstruction: a size makes the feature of the draw again");

   for (uint32_t i = 0; i < IDLE_FRAMES - 2; i++)
      draw(other_preset);
   Check(count() == Counts(0, 0), "Ray Reconstruction: the other feature stays for a while");
   draw(other_preset);
   Check(count() == Counts(0, 1), "Ray Reconstruction: then it's released");
   for (uint32_t i = 0; i < 3 * IDLE_FRAMES; i++)
      draw(other_preset);
   Check(count() == Counts(0, 0), "Ray Reconstruction: the one that draws never is");
   draw(PLAIN);
   Check(gpu.reset && count() == Counts(1, 0), "Ray Reconstruction: the other one is made again when it's drawn with");
   for (uint32_t i = 0; i < 3 * IDLE_FRAMES; i++)
      draw(PLAIN, 0);
   Check(count() == Counts(0, 0), "Ray Reconstruction: never released with 0 frames");
   ReleaseResources(state);
   Begin(command_buffer);
   Check(count() == Counts(0, 2) && gpu.faults == 0, "Ray Reconstruction: both go with the provider's resources");
   Vk::RemovePoolCommandBuffers(*GetDispatch().objects, POOL);
}

FfxFsr::State StartFsr3()
{
   FfxFsr::State state;
   Check(FfxFsr::Init(state, device, false), "FSR 3: starts");
   return state;
}

XeSS::State StartXess()
{
   XeSS::State state;
   Check(XeSS::Init(state, device), "XeSS: starts");
   return state;
}

void VKAPI_CALL GetProperties(VkPhysicalDevice, VkPhysicalDeviceProperties* properties)
{
   *properties = {.apiVersion = VK_API_VERSION_1_3};
}

void SetExecute(const wchar_t* library)
{
   reinterpret_cast<void (*)(bool (*)(void*, VkCommandBuffer, bool))>(GetProcAddress(LoadLibraryW(library), "TestSetExecute"))(&Execute);
}
} // namespace

int main()
{
   handle_object = &handle_object;
   command_buffer_objects.fill(&handle_object);
   instance_objects.fill(&instance_objects);
   const VkInstance instance = reinterpret_cast<VkInstance>(&instance_objects);
   const PFN_vkGetInstanceProcAddr find = [](VkInstance, const char* name) -> PFN_vkVoidFunction {
      return std::string_view(name) == "vkGetPhysicalDeviceProperties" ? reinterpret_cast<PFN_vkVoidFunction>(&GetProperties) : nullptr;
   };
   Hooks::Vulkan::RegisterInstance(instance, find, VK_API_VERSION_1_3, nullptr);
   const Hooks::Vulkan::DeviceCreation creation = {.queue_families = {0}, .storage_read_without_format = true, .storage_write_without_format = true, .shader_int16 = true};
   Hooks::Vulkan::RegisterDevice(device, VK_NULL_HANDLE, instance, find, [](VkDevice, const char*) -> PFN_vkVoidFunction { return nullptr; }, 0, creation);
   const std::shared_ptr<Hooks::Vulkan::DeviceDispatch> dispatch = Hooks::Vulkan::FindDevice(device);
   dispatch->objects = std::make_shared<Vk::Objects>();
   // Only whether there is one is asked here
   dispatch->upscalers = std::shared_ptr<DeviceState>(std::shared_ptr<DeviceState>(), reinterpret_cast<DeviceState*>(&handle_object));
   SetExecute(L"libxess.dll");
   SetExecute(L"amd_fidelityfx_upscaler_vk.dll");

   TestTracking();
   TestProvider("DLSS", &StartDlss, false);
   TestRayReconstruction();
   TestProvider("FSR 3", &StartFsr3, true);
   TestProvider("XeSS", &StartXess, true);
   for (const uint32_t version : {VK_API_VERSION_1_0, VK_API_VERSION_1_1})
   {
      std::array<void*, 4> old_instance_objects;
      old_instance_objects.fill(&old_instance_objects);
      void* old_device_object = &old_device_object;
      const VkInstance old_instance = reinterpret_cast<VkInstance>(&old_instance_objects);
      const VkDevice old_device = reinterpret_cast<VkDevice>(&old_device_object);
      Hooks::Vulkan::RegisterInstance(old_instance, find, version, nullptr);
      Hooks::Vulkan::RegisterDevice(old_device, VK_NULL_HANDLE, old_instance, find, [](VkDevice, const char*) -> PFN_vkVoidFunction { return nullptr; }, 0, creation);
      FfxFsr::State state;
      const bool starts = FfxFsr::Init(state, old_device, false);
      Check(starts == (version != VK_API_VERSION_1_0), version == VK_API_VERSION_1_0 ? "FSR 3: refused on a Vulkan 1.0 instance" : "FSR 3: not on one of 1.1");
   }
   dispatch->upscalers.reset();
   std::printf("%d failures\n", failures);
   return failures;
}
