// Luma's part of DLSS-G and FSR frame generation on Vulkan (VulkanDlssG.cpp, VulkanFfxFg.cpp) with a Streamline and an AMD library that generate
// nothing: how it goes on when one of them refuses something, with a second device, and with the next swapchain. No Vulkan call leaves this process.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <framegeneration/include/ffx_framegeneration.h>

#include "Compatibility/CompatibilityModule.hpp"
#include "Effects/FrameGeneration/DlssG.hpp"
#include "Effects/FrameGeneration/Reflex.hpp"
#include "Effects/FrameGeneration/StreamlineRuntime.hpp"
#include "Effects/FrameGeneration/Vulkan/VulkanFrameGenerationProviders.hpp"
#include "Effects/LowLatency/FramePacer.hpp"
#include "Effects/SuperResolution/Vulkan/VulkanNgxSession.hpp"
#include "FakeFfx.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanQueues.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/MonitorDisplay.hpp"
#include "System/Paths.hpp"

using namespace Luma;
using namespace Luma::Effects;
using Hooks::Vulkan::DeviceDispatch;

namespace {
int failures = 0;
FG::Provider picked = FG::Provider::Auto;
std::filesystem::path runtime_directory; // Empty: this program's

void Check(bool passed, const char* what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what);
   failures += passed ? 0 : 1;
}

template <typename Handle>
Handle ToHandle(uint64_t value)
{
   return (Handle)value;
}

constexpr VkSwapchainCreateInfoKHR SWAPCHAIN = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
   .minImageCount = 3,
   .imageFormat = VK_FORMAT_A2B10G10R10_UNORM_PACK32,
   .imageExtent = {1920, 1080},
   .presentMode = VK_PRESENT_MODE_IMMEDIATE_KHR};
const HWND WINDOW = ToHandle<HWND>(1);

std::vector<std::string> logged;
double limited_ms = 0.0; // The last interval the frame limiter was given
uint32_t limits = 0, limits_at_present = 0; // The limiter's waits, and those of them by the last present's end
std::string calls; // The limiter's and Reflex's

// ---- The driver ----

const VkQueue GAME_QUEUE = ToHandle<VkQueue>(21);

template <typename Function>
Function GetFakeDriver(const char* name)
{
   return reinterpret_cast<Function>(GetProcAddress(GetModuleHandleW(L"vulkan-1.dll"), name));
}

// Before the library is loaded there is none
void UseQueue(VkQueue queue)
{
   if (const auto use = GetFakeDriver<void (*)(VkQueue)>("TestUseQueue"))
      use(queue);
}

void SetFakes(DeviceDispatch& dispatch, uint64_t handle)
{
   dispatch.device = ToHandle<VkDevice>(handle);
   dispatch.graphics_queue = GAME_QUEUE;
   dispatch.graphics_queue_use = std::make_shared<Hooks::Vulkan::GraphicsQueueUse>();
   dispatch.graphics_queue_family = 0;
   dispatch.creation.storage_read_without_format = dispatch.creation.storage_write_without_format = dispatch.creation.shader_int16 = true;
   dispatch.get_device_queue = [](VkDevice, uint32_t, uint32_t index, VkQueue* queue) { *queue = ToHandle<VkQueue>(22 + index); };
   dispatch.functions.CreateFence = [](VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence) {
      *fence = ToHandle<VkFence>(31);
      return VK_SUCCESS;
   };
   dispatch.functions.DestroyFence = [](VkDevice, VkFence, const VkAllocationCallbacks*) {};
   dispatch.functions.CreateCommandPool = [](VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* pool) {
      *pool = ToHandle<VkCommandPool>(71);
      return VK_SUCCESS;
   };
   dispatch.functions.AllocateCommandBuffers = [](VkDevice, const VkCommandBufferAllocateInfo*, VkCommandBuffer* command_buffer) {
      *command_buffer = ToHandle<VkCommandBuffer>(72);
      return VK_SUCCESS;
   };
   dispatch.functions.DestroyCommandPool = [](VkDevice, VkCommandPool, const VkAllocationCallbacks*) {};
   dispatch.functions.WaitForFences = [](VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) { return VK_SUCCESS; };
   dispatch.functions.ResetFences = [](VkDevice, uint32_t, const VkFence*) { return VK_SUCCESS; };
   dispatch.functions.BeginCommandBuffer = [](VkCommandBuffer, const VkCommandBufferBeginInfo*) { return VK_SUCCESS; };
   dispatch.functions.EndCommandBuffer = [](VkCommandBuffer) { return VK_SUCCESS; };
   dispatch.functions.CmdPipelineBarrier = [](VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags, uint32_t, const VkMemoryBarrier*, uint32_t,
                                              const VkBufferMemoryBarrier*, uint32_t, const VkImageMemoryBarrier*) {};
   dispatch.functions.QueueSubmit = [](VkQueue queue, uint32_t, const VkSubmitInfo*, VkFence) {
      UseQueue(queue);
      return VK_SUCCESS;
   };
   dispatch.device_wait_idle = [](VkDevice) {
      UseQueue(GAME_QUEUE);
      return VK_SUCCESS;
   };
}

struct FakeDispatch : DeviceDispatch
{
   explicit FakeDispatch(uint64_t handle) { SetFakes(*this, handle); }
};

Hooks::Vulkan::InstanceDispatch CreateInstanceDispatch()
{
   Hooks::Vulkan::InstanceDispatch instance;
   instance.get_physical_device_surface_present_modes = [](VkPhysicalDevice, VkSurfaceKHR, uint32_t* count, VkPresentModeKHR*) {
      *count = 0;
      return VK_SUCCESS;
   };
   instance.get_physical_device_format_properties = [](VkPhysicalDevice, VkFormat, VkFormatProperties* properties) {
      properties->optimalTilingFeatures = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
   };
   return instance;
}

// A game's device with a provider, which outlives it as a dispatch does
struct Device
{
   FakeDispatch dispatch;
   std::unique_ptr<FG::Vulkan::Provider> provider;
   std::string refusal; // Of the device
   uint64_t frame_id = 0;
   bool has_ui = false; // An image of the UI alone
   FG::DebugView debug_view = FG::DebugView::Off;

   Device(uint64_t handle, std::unique_ptr<FG::Vulkan::Provider> created, const Hooks::Vulkan::InstanceDispatch& instance = CreateInstanceDispatch())
       : dispatch(handle), provider(std::move(created))
   {
      const auto additions = provider->Prepare(VK_NULL_HANDLE, instance);
      if (!additions)
      {
         refusal = additions.error();
         return;
      }
      const std::vector<Hooks::Vulkan::AddedQueues> queues = {{0, 1}, {0, 2}, {0, 3}};
      provider->OnCreateDevice(dispatch, std::span(queues).first(additions->queues.size()));
   }

   // The error, empty when it's made
   std::string CreateSwapchain(VkSwapchainKHR old = VK_NULL_HANDLE)
   {
      VkSwapchainCreateInfoKHR info = SWAPCHAIN;
      info.oldSwapchain = old;
      const auto swapchain = provider->CreateSwapchain(info, WINDOW);
      return swapchain ? "" : swapchain.error();
   }

   struct Frame
   {
      bool generates = false;
      uint32_t frames = 0;
   };

   Frame Present(uint32_t generated_frames = 1)
   {
      FG::Vulkan::FrameInputs inputs;
      inputs.constants.render_size = {1920, 1080};
      inputs.depth.image = inputs.motion_vectors.image = ToHandle<VkImage>(41);
      inputs.depth.extent = inputs.motion_vectors.extent = {1920, 1080, 1};
      if (has_ui)
         inputs.ui = {.image = ToHandle<VkImage>(42), .format = SWAPCHAIN.imageFormat, .extent = {1920, 1080, 1}};
      frame_id++;
      Frame frame;
      frame.generates = provider->BeginFrame({.config = {.generate = true, .generated_frames = generated_frames, .fps_limit = 100.f, .debug_view = debug_view}, .inputs = inputs, .frame_id = frame_id});
      provider->Present(dispatch.graphics_queue, {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR});
      frame.frames = provider->EndFrame(frame_id).frames;
      limits_at_present = limits;
      provider->StartFrame(frame_id + 1);
      return frame;
   }
};

// ---- Streamline ----

struct
{
   bool ngx_is_free = true;
   sl::Result support = sl::Result::eOk, set_options = sl::Result::eOk;
   uint32_t generated_frames = 0; // By the last options it took
   bool keeps_queue_free = true; // By all of them: Streamline wants one mode
} streamline;

FG::Streamline::Api CreateApi()
{
   FG::Streamline::Api api;
   api.set_vulkan_info = [](const sl::VulkanInfo&) { return sl::Result::eOk; };
   api.get_requirements = [](sl::Feature, sl::FeatureRequirements&) { return sl::Result::eOk; };
   api.set_constants = [](const sl::Constants&, const sl::FrameToken&, const sl::ViewportHandle&) { return sl::Result::eOk; };
   api.set_tags = [](const sl::FrameToken&, const sl::ViewportHandle&, const sl::ResourceTag*, uint32_t, sl::CommandBuffer*) { return sl::Result::eOk; };
   api.get_feature_function = [](sl::Feature, const char* name, void*& function) {
      static constexpr auto SET_OPTIONS = [](const sl::ViewportHandle&, const sl::DLSSGOptions& options) {
         streamline.keeps_queue_free &= options.queueParallelismMode == sl::DLSSGQueueParallelismMode::eBlockNoClientQueues;
         if (streamline.set_options == sl::Result::eOk)
            streamline.generated_frames = options.mode == sl::DLSSGMode::eOff ? 0 : options.numFramesToGenerate;
         return streamline.set_options;
      };
      static constexpr auto GET_STATE = [](const sl::ViewportHandle&, sl::DLSSGState& state, const sl::DLSSGOptions*) {
         state.numFramesToGenerateMax = 3;
         state.numFramesActuallyPresented = streamline.generated_frames + 1;
         return sl::Result::eOk;
      };
      if (std::string_view(name) == "slDLSSGSetOptions")
         function = reinterpret_cast<void*>(static_cast<PFun_slDLSSGSetOptions*>(SET_OPTIONS));
      else
         function = reinterpret_cast<void*>(static_cast<PFun_slDLSSGGetState*>(GET_STATE));
      return sl::Result::eOk;
   };
   return api;
}

void VKAPI_CALL DoNothing() {}

// Streamline's answer for a GPU that DXVK's dxgi.dll hides. FakeDxgi.dll only has its version, and gets the name in a folder of its own: next to the
// tests they would load it instead of Windows's.
void TestHiddenGpu()
{
   constexpr const char* OTHER = "the GPU or its settings don't support it";
   Hooks::Vulkan::InstanceDispatch instance = CreateInstanceDispatch();
   const auto refuse = [&](sl::Result support) {
      streamline.support = support;
      const Device game(10, FG::Vulkan::CreateDlssG(), instance);
      streamline.support = sl::Result::eOk;
      return game.refusal;
   };
   Check(refuse(sl::Result::eErrorNoSupportedAdapterFound) == OTHER, "DLSS-G: a GPU that isn't found is refused as such without DXVK");
   std::filesystem::create_directories("dxvk");
   std::filesystem::copy_file("FakeDxgi.dll", "dxvk/dxgi.dll", std::filesystem::copy_options::overwrite_existing);
   const HMODULE dxgi = LoadLibraryW(std::filesystem::absolute("dxvk/dxgi.dll").c_str());
   Check(dxgi && GetModuleHandleW(L"dxgi.dll") == dxgi, "DLSS-G: DXVK's dxgi.dll is the process's");
   Check(refuse(sl::Result::eErrorNoSupportedAdapterFound).contains("dxgi.hideNvidiaGpu"), "DLSS-G: with it, the reason names DXVK's option");
   Check(refuse(sl::Result::eErrorDriverOutOfDate) == OTHER, "DLSS-G: with it, another reason doesn't");
   picked = FG::Provider::DlssG;
   Check(refuse(sl::Result::eErrorNoSupportedAdapterFound).contains("restart the game"), "DLSS-G: picked by name after DXVK's instance, the game has to be restarted");
   instance.asked_for_nvidia = true;
   Check(refuse(sl::Result::eErrorNoSupportedAdapterFound).contains("dxgi.hideNvidiaGpu"), "DLSS-G: picked before it, the user hides the GPU");
   picked = FG::Provider::Auto;

   constexpr const wchar_t* VARIABLE = L"DXVK_ENABLE_NVAPI";
   const auto has_variable = [&] { return GetEnvironmentVariableW(VARIABLE, nullptr, 0) != 0; };
   const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "Game", .pEngineName = "DXVK", .engineVersion = 7};
   SetEnvironmentVariableW(VARIABLE, nullptr);
   const std::optional<VkApplicationInfo> adapted = FG::Vulkan::AdaptDxvk(application, false);
   Check(adapted && std::string_view(adapted->pEngineName) != "DXVK" && adapted->pApplicationName == application.pApplicationName && adapted->engineVersion == 7,
      "DLSS-G: the driver is told of another engine, and the rest as it is");
   Check(!has_variable(), "DLSS-G: with Auto, DXVK's variable is left alone");
   FG::Vulkan::AdaptDxvk(application, true);
   Check(has_variable(), "DLSS-G: picked by name, it's set");
   FG::Vulkan::RestoreDxvk();
   Check(!has_variable(), "DLSS-G: and taken back");
   SetEnvironmentVariableW(VARIABLE, L"0");
   FG::Vulkan::AdaptDxvk(application, true);
   FG::Vulkan::RestoreDxvk();
   wchar_t value[4] = {};
   Check(GetEnvironmentVariableW(VARIABLE, value, 4) == 1 && value[0] == L'0', "DLSS-G: the user's own stays");
   SetEnvironmentVariableW(VARIABLE, nullptr);
   if (dxgi)
      FreeLibrary(dxgi);
}

// Asked at every look at the device's extensions, so without the libraries
void TestObstacles()
{
   constexpr uint32_t VENDOR_AMD = 0x1002;
   const std::unique_ptr<FG::Vulkan::Provider> dlss = FG::Vulkan::CreateDlssG(), fsr = FG::Vulkan::CreateFsrFg();
   Check(dlss->FindStartObstacle(VENDOR_AMD).contains("the GPU"), "obstacles: DLSS-G can't start on another vendor's GPU");
   Check(dlss->FindStartObstacle(FG::VENDOR_NVIDIA).contains("no sl.interposer.dll"), "obstacles: nor without its library");
   std::filesystem::create_directories("streamline");
   std::ofstream("streamline/sl.interposer.dll").put(' ');
   runtime_directory = "streamline";
   Check(dlss->FindStartObstacle(FG::VENDOR_NVIDIA).empty(), "obstacles: with it, it may");
   Check(fsr->FindStartObstacle(VENDOR_AMD).contains("no amd_fidelityfx_framegeneration_vk.dll"), "obstacles: FSR can't without its own");
   runtime_directory.clear();
   Check(fsr->FindStartObstacle(VENDOR_AMD).empty() && !GetModuleHandleW(L"amd_fidelityfx_framegeneration_vk.dll"), "obstacles: with it, it may, and it isn't loaded for that");
}

void TestDlssG()
{
   {
      Device first(11, FG::Vulkan::CreateDlssG());
      streamline.ngx_is_free = false;
      Check(first.CreateSwapchain().contains("NGX"), "DLSS-G: refused while NGX has a destroyed device's objects");
      streamline.ngx_is_free = true;
   }
   Device game(12, FG::Vulkan::CreateDlssG());
   Check(game.refusal.empty() && game.CreateSwapchain().empty(), "DLSS-G: another device can have it then");

   streamline.set_options = sl::Result::eErrorInvalidParameter;
   Check(!game.Present().generates && limited_ms == 0.0, "DLSS-G: nothing runs when its first options are refused");
   streamline.set_options = sl::Result::eOk;
   calls.clear();
   const Device::Frame frame = game.Present();
   Check(frame.generates && frame.frames == 2 && limited_ms == 20.0, "DLSS-G: 2x at 100 FPS renders every 20 ms");
   Check(calls == "limit sleep" + std::to_string(game.frame_id + 1) + " " && limits_at_present == limits - 1, "DLSS-G: the limit, then the sleep, only where the next frame starts");
   Check(game.provider->GetLatencyMs() == 12.0, "DLSS-G: Reflex tells the latency");
   streamline.set_options = sl::Result::eErrorInvalidParameter;
   const Device::Frame refused = game.Present(3);
   Check(refused.generates && refused.frames == 2 && limited_ms == 20.0, "DLSS-G: with 4x refused it goes on with 2x, and the limit with it");
   streamline.set_options = sl::Result::eOk;
   Check(game.Present(3).frames == 4 && limited_ms == 40.0, "DLSS-G: 4x once it's taken");
   Check(game.provider->TurnOff() && streamline.generated_frames == 0 && streamline.keeps_queue_free, "DLSS-G: it never blocks the game's queue, turned off neither");
   game.provider->DestroySwapchain();
}

// ---- FSR ----

void TestFsr()
{
   Device first(11, FG::Vulkan::CreateFsrFg()), second(12, FG::Vulkan::CreateFsrFg());
   if (!first.refusal.empty())
      return Check(false, first.refusal.c_str());
   FakeFfxState& library = *reinterpret_cast<PfnTestGetState>(GetProcAddress(GetModuleHandleW(L"amd_fidelityfx_framegeneration_vk.dll"), "TestGetState"))();

   library.has_versions = false;
   Check(second.CreateSwapchain().contains("no version"), "FSR: refused on a card without a version");
   library.has_versions = true;
   Check(first.CreateSwapchain().empty() && library.device == first.dispatch.device, "FSR: another device can have it then");
   Check(second.CreateSwapchain().contains("another Vulkan device") && library.device == first.dispatch.device,
      "FSR: a second one is refused before the library, which keeps the last one it's given, hears of it");

   first.provider->DestroySwapchain();
   library.device = nullptr;
   Check(first.CreateSwapchain(ToHandle<VkSwapchainKHR>(91)).contains("restart the game") && !library.device, "FSR: the driver's swapchain isn't given to the library to replace");
   Check(first.CreateSwapchain().empty(), "FSR: without one it can start again");

   uint32_t frames = 0;
   for (int i = 0; i < 20; i++)
      frames = first.Present().frames;
   Check(frames == 2, "FSR: two frames a present");
   Check(limited_ms == 20.0 && limits_at_present == limits - 1, "FSR: the limit waits only where the next frame starts");
   first.provider->DestroySwapchain();
   Check(first.CreateSwapchain().empty(), "FSR: the next swapchain");
   const uint32_t at_first = first.Present().frames;
   frames = first.Present().frames;
   Check(at_first == 1 && frames == 2, "FSR: its presents are counted from zero, as the library does");
   first.provider->DestroySwapchain();
}

// What the library could draw on Vulkan and Luma doesn't let it
void TestFsrNotDrawn()
{
   Device game(14, FG::Vulkan::CreateFsrFg());
   if (!game.refusal.empty() || !game.CreateSwapchain().empty())
      return Check(false, "FSR: a swapchain for a UI image and the pacing lines");
   const FakeFfxState& library = *reinterpret_cast<PfnTestGetState>(GetProcAddress(GetModuleHandleW(L"amd_fidelityfx_framegeneration_vk.dll"), "TestGetState"))();
   const auto count = [](std::string_view text) { return std::ranges::count_if(logged, [&](const std::string& message) { return message.contains(text); }); };
   game.Present();
   Check(count("UI's own image") == 0 && count("pacing lines") == 0, "FSR: nothing is logged about a UI image or pacing lines nobody asked for");
   game.has_ui = true;
   game.debug_view = FG::DebugView::PacingLines;
   const bool generates = game.Present().generates && game.Present().generates;
   Check(generates && library.ui_images == 0, "FSR: a UI image isn't registered, the library would draw it over images that have the UI");
   Check(!(library.flags & FFX_FRAMEGENERATION_FLAG_DRAW_DEBUG_PACING_LINES), "FSR: the pacing lines aren't asked for, Luma's composition doesn't draw them");
   Check(count("UI's own image") == 1 && count("pacing lines") == 1, "FSR: the log has the reason of both, once");
   game.provider->DestroySwapchain();
}

// DXVK's threads: one submits, one presents and makes its swapchains. It has a lock around its calls on the queue, vkDeviceWaitIdle's too, but not
// around those of the swapchain.
void TestQueue()
{
   Device game(13, FG::Vulkan::CreateFsrFg());
   const auto get_overlaps = GetFakeDriver<int (*)()>("TestGetOverlaps");
   std::atomic<bool> ended = false;
   std::jthread watchdog([&] {
      for (int i = 0; i < 2000 && !ended; i++)
         Sleep(10);
      if (!ended)
      {
         Check(false, "FSR: the game's threads and the library wait for each other");
         TerminateProcess(GetCurrentProcess(), 1);
      }
   });
   std::mutex game_lock;
   std::atomic<int> submitted = 0;
   std::jthread submits([&](const std::stop_token& stop) {
      while (!stop.stop_requested())
      {
         {
            std::scoped_lock lock(game_lock);
            const Hooks::Vulkan::QueueCall call(game.dispatch, GAME_QUEUE);
            UseQueue(GAME_QUEUE);
         }
         submitted++;
         std::this_thread::yield();
      }
   });
   bool made = true;
   for (int round = 0; round < 200; round++)
   {
      const int before = submitted;
      made &= game.CreateSwapchain().empty();
      for (int i = 0; i < 3; i++)
      {
         std::scoped_lock lock(game_lock);
         game.Present();
      }
      {
         std::scoped_lock lock(game_lock);
         game.provider->WaitIdle();
      }
      game.provider->DestroySwapchain();
      while (submitted == before)
         std::this_thread::yield();
   }
   submits = {};
   ended = true;
   Check(made && get_overlaps() == 0, "FSR: its calls on the game's queue and the game's take turns while its swapchain is made and destroyed");
   Check(game.dispatch.graphics_queue_use->library_queue == VK_NULL_HANDLE, "FSR: without its swapchain the game's calls take no lock");
}
} // namespace

// The interposer's, which is this program (GetInterposer)
#pragma comment(linker, "/export:vkGetInstanceProcAddr /export:vkGetDeviceProcAddr")

extern "C" PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance, const char* name)
{
   if (std::string_view(name) != "vkCreateWin32SurfaceKHR")
      return &DoNothing;
   constexpr PFN_vkCreateWin32SurfaceKHR CREATE = [](VkInstance, const VkWin32SurfaceCreateInfoKHR*, const VkAllocationCallbacks*, VkSurfaceKHR* surface) {
      *surface = ToHandle<VkSurfaceKHR>(51);
      return VK_SUCCESS;
   };
   return reinterpret_cast<PFN_vkVoidFunction>(CREATE);
}

extern "C" PFN_vkVoidFunction VKAPI_CALL vkGetDeviceProcAddr(VkDevice, const char* name)
{
   constexpr PFN_vkCreateSwapchainKHR CREATE = [](VkDevice, const VkSwapchainCreateInfoKHR*, const VkAllocationCallbacks*, VkSwapchainKHR* swapchain) {
      *swapchain = ToHandle<VkSwapchainKHR>(61);
      return VK_SUCCESS;
   };
   constexpr PFN_vkQueuePresentKHR PRESENT = [](VkQueue, const VkPresentInfoKHR*) { return VK_SUCCESS; };
   if (std::string_view(name) == "vkCreateSwapchainKHR")
      return reinterpret_cast<PFN_vkVoidFunction>(CREATE);
   if (std::string_view(name) == "vkQueuePresentKHR")
      return reinterpret_cast<PFN_vkVoidFunction>(PRESENT);
   return &DoNothing; // Those whose result nothing reads
}

// Of the rest of Core, as much as the providers need
namespace Luma {
void Log::Write(Level, std::string_view message)
{
   logged.emplace_back(message);
}

bool Compatibility::HasGameStreamline()
{
   return false;
}

System::Display::Info System::Display::Query(HWND, IDXGIOutput*)
{
   return {};
}

std::filesystem::path System::Modules::GetPath(HMODULE module)
{
   std::wstring path(MAX_PATH, L'\0');
   path.resize(GetModuleFileNameW(module, path.data(), DWORD(path.size())));
   return path;
}

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view, std::wstring_view, std::wstring_view)
{
   return runtime_directory.empty() ? Modules::GetPath(nullptr).parent_path() : runtime_directory;
}

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

void Scope::AddIgnoredModule(void*) {}

namespace Vulkan {
uint32_t FindQueueFamily(VkQueue)
{
   return 0;
}

void RecordQueueFamily(VkQueue, uint32_t) {}

std::string FindMissingFeature(const DeviceCreation&, uint8_t, std::span<const UpscalerFeature>)
{
   return {};
}
} // namespace Vulkan
} // namespace Hooks

namespace Effects {
void LowLatency::FrameLimiter::Wait(double interval_ms)
{
   limited_ms = interval_ms;
   limits++;
   calls += "limit ";
}

std::unique_lock<std::mutex> SR::Vulkan::NgxSession::LockCalls()
{
   static std::mutex mutex;
   return std::unique_lock(mutex);
}

bool SR::Vulkan::NgxSession::AddUser(VkDevice)
{
   return streamline.ngx_is_free;
}

void SR::Vulkan::NgxSession::SetStarted(VkDevice) {}

bool SR::Vulkan::NgxSession::RemoveUser(VkDevice)
{
   return false;
}

namespace FG {
Provider GetProvider()
{
   return picked;
}

const Options& GetOptions()
{
   static const Options OPTIONS;
   return OPTIONS;
}

uint32_t ClampGeneratedFrames(uint32_t requested, const Capabilities& capabilities)
{
   return std::clamp(requested, 1u, capabilities.max_generated_frames);
}

namespace Streamline {
bool Initialize(sl::RenderAPI)
{
   return true;
}

void Shutdown() {}

sl::Result GetAdapterSupport(const sl::AdapterInfo&)
{
   return streamline.support;
}

void IgnoreModules() {}

const Api& GetApi()
{
   static const Api API = CreateApi();
   return API;
}

HMODULE GetInterposer()
{
   return GetModuleHandleW(nullptr);
}

sl::Constants BuildConstants(const FrameConstants&, bool)
{
   return {};
}
} // namespace Streamline

namespace Reflex {
bool Load(State&, bool)
{
   return true;
}

void Unload(State&) {}

bool SetMode(State&, LowLatencyMode)
{
   return true;
}

void MarkPresentStart(State&, uint64_t) {}

void MarkPresentEnd(State&, uint64_t) {}

void Sleep(State&, uint64_t frame_id)
{
   calls += "sleep" + std::to_string(frame_id) + " ";
}

double GetLatencyMs(const State&)
{
   return 12.0;
}

const sl::FrameToken* GetFrameToken(State&, uint64_t)
{
   static const int TOKEN = 0; // Only passed on
   return reinterpret_cast<const sl::FrameToken*>(&TOKEN);
}
} // namespace Reflex
} // namespace FG
} // namespace Effects
} // namespace Luma

int main()
{
   setvbuf(stdout, nullptr, _IONBF, 0); // A crash comes after the last check
   TestObstacles();
   TestHiddenGpu();
   TestDlssG();
   TestFsr();
   TestFsrNotDrawn();
   TestQueue();
   std::printf("%d failed\n", failures);
   return failures;
}
