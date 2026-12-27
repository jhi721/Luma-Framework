// Luma's frame generation in a D3D11 app on DXVK's d3d11.dll and dxgi.dll, which waits for its presents where the device lets it. Each frame has a color
// of its own, so the images that reach the driver (PresentLayer.cpp) tell which frame each is of. A present, or a wait for the swapchain, that doesn't
// come back in ten seconds ends the app.
// Usage: DxvkFrameGenerationTest.exe <the module's vulkan-1.dll> <mode> [SDR|HDR10|scRGB]. The output is given where Luma has to present it through a DXGI
// swapchain of its own, as NVIDIA's driver breaks HDR in DXVK's. The modes:
// - "fsr", "xess", "dlssg": the provider that generates. "off": frame generation is off at the start.
// - "later": DLSS-G is picked while the app runs, and DXVK's instance outlives the device. "laterdevice": the same with FSR FG, and the next device generates.
// - "vsync30", "vsync5", "offvsync30": only VSync on and off with FSR's, every so many frames, and new sizes, under the validation layer
//   (DXVK_DEBUG=validation), whose errors end the app.
// - "output": what a game does with its window, and what can go wrong with Luma's own swapchain.
// - "windows": the game leaves one window's swapchain and presents from another, in a mod without frame generation.
// After its steps it presents until its stdin closes, and does some of it again on another device. Exit code: the failures.

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#define VK_USE_PLATFORM_WIN32_KHR
#include <Windows.h>
#include <DirectXPackedVector.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include "../VulkanCaptureTest/GpuLock.hpp"
#include "CrashReport.hpp"
#include "DxgiCapture.hpp"
#include "PresentLayer.hpp"
#include "ReShadeLayer.hpp"

using Microsoft::WRL::ComPtr;

namespace {
constexpr uint32_t COLORS = 24; // Of as many frames
constexpr const char* FILL = "RWTexture2D<float4> output : register(u0); [numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { output[id.xy] = 0.5; }";

constexpr bool HAS_HELPER = sizeof(void*) == 4; // Frame generation runs in Luma-Upscaler.exe then

int failures = 0;
std::atomic<bool> quit = false;
std::atomic<int64_t> last_progress = 0; // Milliseconds. 0: nothing to wait for yet.
std::atomic<const char*> step = "the start";

void Report(bool passed, const std::string& what, const std::string& detail)
{
   printf("%s %s: %s\n", passed ? "ok  " : "FAIL", what.c_str(), detail.c_str());
   fflush(stdout);
   failures += passed ? 0 : 1;
}

[[noreturn]] void Fail(const char* what, uint32_t code)
{
   printf("FAILED: %s (0x%08X), at %s\n", what, code, step.load());
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), 1); // Nothing more goes to a device that may be lost
   std::abort();
}

// Crash.dmp has the stacks of all threads then
[[noreturn]] void FailStuck(const char* what)
{
   printf("FAILED: %s, at %s\n", what, step.load());
   CrashReport::WriteHere(WAIT_TIMEOUT);
   std::abort();
}

void Check(HRESULT result, const char* what)
{
   if (FAILED(result))
      Fail(what, uint32_t(result));
}

int64_t GetMilliseconds()
{
   return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

HWND CreateAppWindow(int x, DWORD style)
{
   return CreateWindowExW(style, L"LumaDxvkFrameGenerationTest", L"Luma DXVK frame generation test", WS_POPUP | WS_VISIBLE, x, 0, 640, 360, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
}

// Providers only generate for the foreground window, and Windows gives it to the process of the last input
void TakeFocus(HWND window)
{
   for (int i = 0; i < 20 && GetForegroundWindow() != window; i++)
   {
      keybd_event(VK_MENU, 0, 0, 0);
      SetForegroundWindow(window);
      keybd_event(VK_MENU, 0, KEYEVENTF_KEYUP, 0);
      Sleep(25);
   }
   if (GetForegroundWindow() != window)
      Fail("the window can't get the focus", 0);
}

// Told before the call is passed on. What is gone, still in use or used by two threads ends the app there, so the GPU never gets it: one like it may
// have lost the GPU before. The others are only reported.
VkBool32 VKAPI_CALL OnValidationError(VkDebugUtilsMessageSeverityFlagBitsEXT, VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*)
{
   const std::string id = data->pMessageIdName ? data->pMessageIdName : "";
   const std::string text = data->pMessage ? data->pMessage : "";
   if (id == "VUID-vkCmdDispatch-OpImageWrite-08795" && text.contains("variable \"rw_output\"")) // FSR's own, see IsAboutFsr in FrameGenerationTest.cpp
      return VK_FALSE;
   Report(false, "validation, " + id, text);
   for (const char* word : {"THREADING", "Threading", "thread", "-parameter", "Invalid", "in use", "in-use", "destroyed", "freed", "pending", "signaled", "WRITE_AFTER_PRESENT", "PRESENT_AFTER_WRITE"})
   {
      if (!id.contains(word) && !text.contains(word))
         continue;
      Sleep(100); // The GPU ends what it has: the end of an app in the middle of FSR's work is a driver error by itself
      Fail("ended at a validation error, before the call was passed on", 0);
   }
   return VK_FALSE;
}

// Another device of the app's d3d11.dll, made and destroyed, with the system's DXGI adapter: DXVK makes an instance for it too. On AMD something does the
// same in vkCreateSwapchainKHR, where the driver presents through DXGI.
void MakeAnotherDevice()
{
   wchar_t path[MAX_PATH] = L"";
   GetSystemDirectoryW(path, MAX_PATH);
   const auto create_factory = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(LoadLibraryW((std::wstring(path) + L"\\dxgi.dll").c_str()), "CreateDXGIFactory1"));
   const auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(GetModuleHandleW(L"d3d11.dll"), "D3D11CreateDevice"));
   ComPtr<IDXGIFactory1> factory;
   ComPtr<IDXGIAdapter> adapter;
   ComPtr<ID3D11Device> device;
   Check(create_factory ? create_factory(IID_PPV_ARGS(&factory)) : E_FAIL, "the system's CreateDXGIFactory1");
   HRESULT result = E_FAIL;
   for (UINT i = 0; FAILED(result) && SUCCEEDED(factory->EnumAdapters(i, &adapter)); i++)
      result = create(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, nullptr);
   Check(result, "another D3D11CreateDevice");
}

class Presenter
{
public:
   explicit Presenter(HWND window) : window(window)
   {
      const HMODULE d3d11 = LoadLibraryW(L"d3d11.dll"); // DXVK's, from the app's folder
      const auto create = d3d11 ? reinterpret_cast<PFN_D3D11_CREATE_DEVICE>(GetProcAddress(d3d11, "D3D11CreateDevice")) : nullptr;
      Check(create ? S_OK : E_FAIL, "d3d11.dll");
      Check(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "D3D11CreateDevice");
      ComPtr<ID3DBlob> code;
      Check(D3DCompile(FILL, strlen(FILL), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, nullptr), "D3DCompile");
      Check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader), "CreateComputeShader");
      const D3D11_TEXTURE2D_DESC desc = {.Width = 64, .Height = 64, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_UNORDERED_ACCESS};
      ComPtr<ID3D11Texture2D> texture;
      Check(device->CreateTexture2D(&desc, nullptr, &texture), "CreateTexture2D");
      Check(device->CreateUnorderedAccessView(texture.Get(), nullptr, &view), "CreateUnorderedAccessView");
   }

   // Another window's, on the same device
   Presenter(HWND window, const Presenter& other) : window(window), device(other.device), context(other.context), shader(other.shader), view(other.view) {}

   ~Presenter() { DestroySwapchain(); }

   Presenter(const Presenter&) = delete;
   Presenter& operator=(const Presenter&) = delete;

   // `waitable`: the app waits for the swapchain's latency object before each frame. Else DXVK does it, in Present.
   void CreateSwapchain(uint32_t width, uint32_t height, bool waitable)
   {
      SetWindowPos(window, nullptr, 0, 0, int(width), int(height), SWP_NOZORDER | SWP_NOACTIVATE);
      this->width = width;
      ComPtr<IDXGIDevice1> dxgi_device;
      ComPtr<IDXGIAdapter> adapter;
      ComPtr<IDXGIFactory2> factory;
      Check(device.As(&dxgi_device), "IDXGIDevice1");
      Check(dxgi_device->SetMaximumFrameLatency(1), "SetMaximumFrameLatency");
      Check(dxgi_device->GetAdapter(&adapter), "GetAdapter");
      Check(adapter->GetParent(IID_PPV_ARGS(&factory)), "GetParent");
      flags = waitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
      const DXGI_SWAP_CHAIN_DESC1 desc = {.Width = width, .Height = height, .Format = DXGI_FORMAT_B8G8R8A8_UNORM, .SampleDesc = {1, 0}, .BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT, .BufferCount = 2, .SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD, .Flags = flags};
      Check(factory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr, &swapchain), "CreateSwapChainForHwnd");
      ComPtr<IDXGISwapChain2> swapchain2;
      Check(swapchain.As(&swapchain2), "IDXGISwapChain2");
      latency = waitable ? swapchain2->GetFrameLatencyWaitableObject() : nullptr;
   }

   void DestroySwapchain()
   {
      if (latency)
         CloseHandle(std::exchange(latency, nullptr));
      context->ClearState();
      swapchain.Reset();
      context->Flush();
   }

   void Resize(uint32_t width, uint32_t height)
   {
      SetWindowPos(window, nullptr, 0, 0, int(width), int(height), SWP_NOZORDER | SWP_NOACTIVATE);
      this->width = width;
      context->ClearState();
      Check(swapchain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, flags), "ResizeBuffers");
   }

   void SetFullscreen(bool fullscreen) { Check(swapchain->SetFullscreenState(fullscreen, nullptr), "SetFullscreenState"); }

   void Present()
   {
      MSG message = {};
      while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
         DispatchMessageW(&message);
      if (latency && WaitForSingleObject(latency, 9000) != WAIT_OBJECT_0)
         FailStuck("the swapchain's latency object isn't signaled");
      // Where the module tags its images
      context->CSSetShader(shader.Get(), nullptr, 0);
      context->CSSetUnorderedAccessViews(0, 1, view.GetAddressOf(), nullptr);
      context->Dispatch(1, 1, 1);
      ComPtr<ID3D11Texture2D> back_buffer;
      ComPtr<ID3D11RenderTargetView> target;
      Check(swapchain->GetBuffer(0, IID_PPV_ARGS(&back_buffer)), "GetBuffer");
      Check(device->CreateRenderTargetView(back_buffer.Get(), nullptr, &target), "CreateRenderTargetView");
      const float color[4] = {float(starts.size() % COLORS * 8 + 32) / 255.f, 0x40 / 255.f, 0xC0 / 255.f, 1.f};
      context->ClearRenderTargetView(target.Get(), color);
      const int64_t start = GetMilliseconds();
      starts.push_back(GetMicroseconds());
      Check(swapchain->Present(interval, 0), "Present");
      longest_ms = std::max(longest_ms, GetMilliseconds() - start);
      last_progress = GetMilliseconds();
   }

   uint32_t interval = 1;
   int64_t longest_ms = 0; // Of the presents
   uint32_t width = 0;
   std::vector<int64_t> starts = {0}; // Of each frame's present, by GetMicroseconds. The first frame is 1.

private:
   HWND window = nullptr;
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   ComPtr<ID3D11ComputeShader> shader;
   ComPtr<ID3D11UnorderedAccessView> view;
   ComPtr<IDXGISwapChain1> swapchain;
   HANDLE latency = nullptr;
   UINT flags = 0;
};

// Which frame's color it is, in the 8 bits the app wrote, or -1: a generated one can have another
int FindFrame(const std::array<int, 3>& color)
{
   const int red = color[0] - 32;
   const int frame = (red + 4) / 8;
   return std::abs(color[1] - 0x40) <= 2 && std::abs(color[2] - 0xC0) <= 2 && red >= -2 && frame < int(COLORS) && std::abs(red - frame * 8) <= 2 ? frame : -1;
}

// From HDR10 or scRGB back to the app's gamma 2.2 at the run's paper white, so that a wrong level is no frame's color
int FindHdrFrame(const PresentedImage& image)
{
   constexpr double PAPER_WHITE_NITS = 203.0;
   std::array<double, 3> bt709_nits = {};
   if (image.color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && image.format == VK_FORMAT_R16G16B16A16_SFLOAT)
   {
      const uint32_t* const texel = image.pixels + size_t(image.extent.width * 10 + 10) * 2;
      for (uint32_t i = 0; i < 3; i++)
         bt709_nits[i] = DirectX::PackedVector::XMConvertHalfToFloat(uint16_t(texel[i / 2] >> i % 2 * 16)) * 80.0;
   }
   else if (image.color_space == VK_COLOR_SPACE_HDR10_ST2084_EXT && image.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
   {
      constexpr double TO_BT709[3][3] = {{1.660491, -0.587641, -0.072850}, {-0.124550, 1.132900, -0.008349}, {-0.018151, -0.100579, 1.118730}};
      std::array<double, 3> bt2020_nits = {};
      for (uint32_t i = 0; i < 3; i++)
      {
         const double power = std::pow((image.pixels[image.extent.width * 10 + 10] >> i * 10 & 0x3FF) / 1023.0, 1.0 / 78.84375);
         bt2020_nits[i] = 10000.0 * std::pow(std::max(power - 0.8359375, 0.0) / (18.8515625 - 18.6875 * power), 1.0 / 0.1593017578125);
      }
      for (uint32_t i = 0; i < 9; i++)
         bt709_nits[i / 3] += TO_BT709[i / 3][i % 3] * bt2020_nits[i % 3];
   }
   else
      return -1;
   std::array<int, 3> color = {};
   for (uint32_t i = 0; i < 3; i++)
      color[i] = int(std::lround(std::pow(std::max(bt709_nits[i], 0.0) / PAPER_WHITE_NITS, 1.0 / 2.2) * 255.0));
   return FindFrame(color);
}

int FindFrame(const PresentedImage& image)
{
   if (image.color_space != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
      return FindHdrFrame(image);
   const uint32_t texel = image.pixels[image.extent.width * 10 + 10];
   const bool is_bgra = image.format == VK_FORMAT_B8G8R8A8_UNORM || image.format == VK_FORMAT_B8G8R8A8_SRGB;
   const bool is_10_bit = image.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
   const auto get = [&](uint32_t channel) { return is_10_bit ? int(std::lround((texel >> channel * 10 & 0x3FF) * 255.0 / 1023.0)) : int(texel >> (is_bgra ? 2 - channel : channel) * 8 & 0xFF); };
   return FindFrame({get(0), get(1), get(2)});
}
} // namespace

int main(int argc, char** argv)
{
   CrashReport::Install();
   RequireGpuLock();
   std::string_view mode = argc >= 3 ? argv[2] : "";
   const std::string_view output = argc == 4 ? argv[3] : "";
   const bool generates = mode != "offvsync30"; // Else the same steps with DXVK alone
   if (!generates)
      mode.remove_prefix(3);
   const uint32_t switch_frames = mode == "vsync30" ? 30 : mode == "vsync5" ? 5
                                                                            : 0;
   const bool later = mode == "later" || mode == "laterdevice";
   if (mode != "fsr" && mode != "xess" && mode != "dlssg" && mode != "off" && mode != "output" && mode != "windows" && !later && switch_frames == 0)
      Fail("usage: <the module's vulkan-1.dll> fsr|xess|dlssg|off|later|laterdevice|vsync30|vsync5|offvsync30|output|windows [the output]", 0);
   const bool any_device = mode == "fsr" || mode == "xess"; // Streamline has one per process
   if (mode != "windows")
      SetEnvironmentVariableA("LUMA_TEST_FRAME_GENERATION", "1"); // The module's option
   const HMODULE luma = LoadLibraryA(argv[1]); // Before Vulkan is loaded, as a proxy dll of a game is
   if (mode == "xess" || !output.empty())
   {
      LoadLibraryW(L"dxgi.dll"); // DXVK's, first: the system's would be the one of this name for the app and d3d11.dll
      if (const char* const error = DxgiCapture::Install())
         Fail(error, 0);
   }
   const auto get_state = reinterpret_cast<const char* (*)()>(GetProcAddress(luma, "LumaFrameGenerationState"));
   const auto set = reinterpret_cast<void (*)(bool, bool)>(GetProcAddress(luma, "LumaFrameGenerationSet"));
   const auto set_setting = reinterpret_cast<bool (*)(const char*, const char*)>(GetProcAddress(luma, "LumaSettingSet"));
   if (!get_state || !set || !set_setting)
      Fail("the module isn't this test's", GetLastError());
   const WNDCLASSW window_class = {.lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = L"LumaDxvkFrameGenerationTest"};
   RegisterClassW(&window_class);
   const HWND window = CreateAppWindow(0, WS_EX_TOOLWINDOW), other_window = CreateAppWindow(900, WS_EX_TOOLWINDOW);

   std::thread([] {
      while (last_progress == 0 || GetMilliseconds() - last_progress < 10'000)
         Sleep(100);
      FailStuck("the app hangs");
   }).detach();
   std::thread([] {
      while (getchar() != EOF)
         ;
      quit = true;
   }).detach();

   PresentLayerCapture capture = nullptr;
   PresentLayerGet get_presented = nullptr;
   PresentLayerGetCounts get_counts = nullptr;
   PresentLayerHasExtension has_extension = nullptr;
   const std::string on = "generating 2 frames with hudless and ui", off = "presenting 1 frames";
   // The state after a few frames, or as soon as it's the wanted one: an SDK takes some to start, and DXVK presents later
   const auto expect = [&](Presenter& presenter, const char* what, const std::string& wanted, HWND focus) {
      step = what;
      std::string state;
      // The helper starts again for each size, in up to seconds, however many frames those are
      const int64_t start = GetMilliseconds();
      for (int i = 0; (i < 400 || (HAS_HELPER && GetMilliseconds() - start < 20'000)) && state != wanted; i++)
      {
         presenter.Present();
         state = i < 12 ? "" : get_state(); // What it was before the step
      }
      if (GetForegroundWindow() != focus)
         Report(false, std::string("the focus, ") + what, "another window took it, and nothing is generated without it: run this again without using the PC");
      Report(state == wanted, what, state + (state == wanted ? "" : " instead of " + wanted));
   };
   // Every frame is presented once or, in what is generated, twice, and in order
   // FSR's library lets go of a frame it has yet to present, with its generated one, when the next one is ready first: its thread was late, as on a busy
   // PC. That is a hitch, and the images are taken again. A frame that is missing while the thread was on time is lost.
   const VkColorSpaceKHR color_space = output == "HDR10" ? VK_COLOR_SPACE_HDR10_ST2084_EXT : output == "scRGB" ? VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT
                                                                                                               : VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
   bool is_through_dxgi = !output.empty();
   const auto check_order = [&](this const auto& self, Presenter& presenter, const char* what, bool generates, uint32_t KEPT = 40, int tries = 3) {
      step = what;
      capture(KEPT, presenter.width);
      DxgiCapture::Capture(KEPT, presenter.width, 16); // FindFrame reads the 11th: whole ones of a 4K display don't fit into a 32 bit app
      const size_t first = presenter.starts.size();
      for (uint32_t i = 0; i < 2 * KEPT; i++)
         presenter.Present();
      std::string order, hitch;
      int last = -1, frames = 0, others = 0, of_last = 0, wrong = 0;
      size_t last_frame = 0; // In `starts`
      int64_t last_returned = 0;
      double latency = 0.0, in_flight = 0.0; // From each frame's present to its own image's, in microseconds and in the app's presents
      for (uint32_t i = 0; i < KEPT; i++)
      {
         PresentedImage image;
         const bool is_dxgis = DxgiCapture::GetPresented(i, &image);
         if (!is_dxgis && !get_presented(i, &image))
            return Report(false, what, "only " + std::to_string(i) + " images were presented");
         const int found = FindFrame(image);
         order += (order.empty() ? "" : " ") + (found < 0 ? std::string("-") : std::to_string(found));
         if (found < 0)
            others++;
         else if (found == last)
            wrong += ++of_last > 2;
         else
         {
            // The first image is of a frame around the capture's start
            const size_t base = last >= 0 ? last_frame : first - std::min<size_t>(first, COLORS / 2);
            const size_t shown = base + (size_t(found) + COLORS - base % COLORS) % COLORS;
            if (last >= 0 && shown != last_frame + 1)
            {
               const int64_t late = last_returned - presenter.starts[std::min(last_frame + 2, presenter.starts.size() - 1)];
               if (generates && of_last == 2 && shown == last_frame + 2 && late > 0)
                  hitch += (hitch.empty() ? "frame " : ", frame ") + std::to_string((last + 1) % int(COLORS)) + " was let go of, the one before it was on its way until " + std::to_string(late) + " us after the present of the one after it";
               else
                  wrong++;
            }
            last = found;
            last_frame = shown;
            of_last = 1;
            if (shown < presenter.starts.size())
            {
               latency += double(image.returned - presenter.starts[shown]);
               in_flight += double(std::ranges::count_if(presenter.starts, [&](int64_t start) { return start > presenter.starts[shown] && start < image.returned; }));
            }
            frames++;
         }
         last_returned = image.returned;
         if (!output.empty() && is_through_dxgi != (is_dxgis && image.color_space == color_space))
            return Report(false, what, "presented through " + std::string(is_dxgis ? "DXGI" : "the driver") + ", VkFormat " + std::to_string(image.format) + " in color space " + std::to_string(image.color_space));
      }
      if (wrong == 0 && !hitch.empty())
      {
         printf("  a hitch, %s: %s: %s\n", what, hitch.c_str(), order.c_str());
         if (tries > 1)
            return self(presenter, what, generates, KEPT, tries - 1);
         wrong++;
      }
      printf("  %s: a frame is shown %.1f ms after the app's present, which has presented %.1f others by then\n", what, latency / std::max(frames, 1) / 1000.0, in_flight / std::max(frames, 1));
      const int wanted = generates ? KEPT / 2 : KEPT;
      Report(wrong == 0 && std::abs(frames - wanted) <= 1 && (generates || others == 0), what, std::to_string(frames) + " of the app's frames in " + std::to_string(KEPT) + " images: " + order);
   };
   const auto load_layer = [&] {
      const HMODULE layer = GetModuleHandleW(L"PresentLayer.dll");
      capture = reinterpret_cast<PresentLayerCapture>(GetProcAddress(layer, "Capture"));
      get_presented = reinterpret_cast<PresentLayerGet>(GetProcAddress(layer, "GetPresented"));
      get_counts = reinterpret_cast<PresentLayerGetCounts>(GetProcAddress(layer, "GetCounts"));
      has_extension = reinterpret_cast<PresentLayerHasExtension>(GetProcAddress(layer, "HasExtension"));
      if (!capture || !get_presented || !get_counts || !has_extension)
         Fail("PresentLayer.dll", 0);
   };
   const auto check_restart = [&](const char* what) {
      const std::string state = get_state();
      Report(state.starts_with("no provider") && state.contains("restart the game"), what, state);
   };
   const auto present = [](Presenter& presenter, uint32_t count) {
      for (uint32_t i = 0; i < count; i++)
         presenter.Present();
   };
   const auto check_longest = [&](Presenter& presenter, const char* what, int64_t limit_ms) {
      step = what;
      presenter.longest_ms = 0;
      present(presenter, 60);
      Report(presenter.longest_ms < limit_ms, what, "the longest of 60 presents took " + std::to_string(presenter.longest_ms) + " ms");
   };
   constexpr std::pair<uint32_t, uint32_t> SIZES[] = {{800, 450}, {560, 320}, {721, 403}, {640, 360}};
   const auto check_sizes = [&](Presenter& presenter, bool is_generating) {
      static std::list<std::string> names; // `step` keeps them
      for (const uint32_t interval : {1, 0})
      {
         presenter.interval = interval;
         for (const auto& [width, height] : SIZES)
         {
            presenter.Resize(width, height);
            const std::string& what = names.emplace_back("resized to " + std::to_string(width) + (interval ? "" : " without VSync"));
            if (is_generating)
               expect(presenter, what.c_str(), on, window);
            else
               present(presenter, 12);
            check_order(presenter, names.emplace_back(what + ", the images").c_str(), is_generating, 12);
         }
      }
   };
   const auto check_environment = [](const char* what) { Report(GetEnvironmentVariableW(L"DXVK_ENABLE_NVAPI", nullptr, 0) == 0, what, "DXVK_ENABLE_NVAPI"); };
   ComPtr<IDXGIFactory1> kept_factory; // And with it DXVK's instance
   if (later)
   {
      const auto create_factory = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1"));
      Check(create_factory ? create_factory(IID_PPV_ARGS(&kept_factory)) : E_FAIL, "CreateDXGIFactory1");
   }
   {
      Presenter presenter(window);
      load_layer();
      check_environment("child processes inherit nothing of Luma's");
      for (const char* const name : {"VK_KHR_present_wait", "VK_KHR_present_wait2"})
         printf("  the driver %s %s\n", has_extension(name) ? "has" : "doesn't have", name);
      const auto set_messenger = reinterpret_cast<PresentLayerSetMessenger>(GetProcAddress(GetModuleHandleW(L"PresentLayer.dll"), "SetMessenger"));
      const auto set_drivers_work = reinterpret_cast<PresentLayerSetDriversWork>(GetProcAddress(GetModuleHandleW(L"PresentLayer.dll"), "SetDriversWork"));
      if (switch_frames != 0 && (!set_messenger || !set_messenger(&OnValidationError)))
         Fail("no validation: is DXVK_DEBUG set to it?", 0);
      presenter.CreateSwapchain(640, 360, true);
      TakeFocus(window);
      if (switch_frames != 0)
      {
         if (generates)
            expect(presenter, "generation", on, window);
         step = "VSync on and off";
         for (uint32_t i = 0; i < 6; i++)
         {
            presenter.interval = i % 2;
            for (uint32_t j = 0; j < switch_frames; j++)
               presenter.Present();
         }
         // With frames DXVK and FSR's threads have yet to present, whose swapchain is out of date
         check_sizes(presenter, generates);
         step = "many sizes";
         for (uint32_t i = 0; i < 12; i++)
         {
            presenter.interval = i % 2;
            presenter.Resize(SIZES[i % 4].first, SIZES[i % 4].second);
            for (uint32_t j = 0; j < 3; j++)
               presenter.Present();
         }
         if (generates)
            expect(presenter, "after many sizes", on, window);
         check_order(presenter, "the images after many sizes", generates);
         step = "another device meanwhile";
         MakeAnotherDevice();
         presenter.Resize(800, 450);
         for (uint32_t i = 0; i < 30; i++)
            presenter.Present();
         step = "another device in vkCreateSwapchainKHR";
         static bool is_made = false;
         set_drivers_work([] {
            MakeAnotherDevice();
            is_made = true;
         });
         presenter.Resize(640, 360);
         for (uint32_t i = 0; i < 30; i++)
            presenter.Present();
         const bool is_drivers = output.empty(); // Luma's own swapchain doesn't call the driver's
         Report(is_made == is_drivers, "the app goes on after another device", is_drivers ? "made in vkCreateSwapchainKHR" : "the driver's vkCreateSwapchainKHR isn't called");
         if (generates)
            expect(presenter, "after the switches", on, window);
      }
      else if (mode == "output")
      {
         const auto get_rate = [&] {
            const int64_t start = GetMicroseconds();
            present(presenter, 120);
            return 120e6 / double(GetMicroseconds() - start);
         };
         step = "the first frames";
         present(presenter, 60);
         check_order(presenter, "with VSync", false);
         DEVMODEW monitor = {.dmSize = sizeof(monitor)};
         EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &monitor);
         const double synced = get_rate();
         Report(std::abs(synced / monitor.dmDisplayFrequency - 1.0) < 0.1, "VSync's rate", std::to_string(synced) + " fps on a display with " + std::to_string(monitor.dmDisplayFrequency) + " Hz");
         presenter.interval = 0;
         present(presenter, 60);
         const double unsynced = get_rate();
         Report(unsynced > synced * 1.5, "the rate without VSync", std::to_string(unsynced) + " fps");
         check_sizes(presenter, false);
         if (output == "SDR") // The same for each output
         {
            step = "many sizes";
            for (uint32_t i = 0; i < 24; i++)
            {
               presenter.interval = i / 2 % 2;
               presenter.Resize(SIZES[i % 4].first, SIZES[i % 4].second);
               present(presenter, i % 4);
            }
            presenter.interval = 1;
            check_order(presenter, "the images after many sizes", false);
            const auto set_extent = reinterpret_cast<PresentLayerSetSurfaceExtent>(GetProcAddress(GetModuleHandleW(L"PresentLayer.dll"), "SetSurfaceExtent"));
            if (!set_extent)
               Fail("SetSurfaceExtent", 0);
            set_extent({560, 320});
            presenter.Resize(720, 400);
            check_order(presenter, "a window that got another size before its swapchain was there", false);
            ShowWindow(window, SW_MINIMIZE);
            check_longest(presenter, "minimized", 1500);
            ShowWindow(window, SW_RESTORE);
            TakeFocus(window);
            check_order(presenter, "restored", false);
            TakeFocus(other_window);
            check_order(presenter, "the focus on another window of the app", false);
            const HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
            TakeFocus(taskbar);
            check_longest(presenter, "without the focus", 150);
            check_order(presenter, "the images without the focus", false);
            TakeFocus(window);
            DxgiCapture::outcome = DxgiCapture::Outcome::Occluded;
            check_longest(presenter, "a window nobody sees", 150);
            DxgiCapture::outcome = DxgiCapture::Outcome::Real;
            check_order(presenter, "seen again", false);
            DxgiCapture::hold_ms = 20; // The game must not draw to an image that has yet to be copied
            presenter.interval = 0;
            check_order(presenter, "a D3D12 queue that lags behind", false);
            presenter.interval = 1;
            check_order(presenter, "the same with VSync", false);
            DxgiCapture::hold_ms = 0;
         }
         step = "fullscreen";
         presenter.Resize(monitor.dmPelsWidth, monitor.dmPelsHeight);
         check_order(presenter, "a window as large as the display", false, 6);
         presenter.SetFullscreen(true);
         present(presenter, 30);
         TakeFocus(other_window);
         present(presenter, 30);
         TakeFocus(window);
         presenter.SetFullscreen(true);
         presenter.Resize(monitor.dmPelsWidth, monitor.dmPelsHeight);
         check_order(presenter, "fullscreen, after the focus was lost", false, 6);
         presenter.SetFullscreen(false);
         presenter.Resize(640, 360);
         check_order(presenter, "in a window again", false);
         presenter.DestroySwapchain();
         presenter.CreateSwapchain(640, 360, false);
         check_order(presenter, "another swapchain, whose latency DXVK keeps", false);
         DxgiCapture::LoseDevice();
         check_longest(presenter, "a lost D3D12 device", 2500);
         DxgiCapture::outcome = DxgiCapture::Outcome::Real;
         check_order(presenter, "on another D3D12 device", false);
         MakeAnotherDevice();
         check_order(presenter, "after another device of the app", false);
         check_longest(presenter, "the end of its steps", 150);
      }
      else if (mode == "windows")
      {
         const auto count_frames = reinterpret_cast<uint64_t (*)()>(GetProcAddress(luma, "LumaFrameCount"));
         if (!count_frames)
            Fail("LumaFrameCount", 0);
         present(presenter, 60);
         Presenter other(other_window, presenter);
         other.CreateSwapchain(640, 360, false);
         const uint64_t before = count_frames();
         present(other, 240);
         const uint64_t frames = count_frames() - before;
         Report(frames >= 100, "the frames of another window go on", std::to_string(frames) + " of 240");
      }
      else if (mode == "off")
      {
         for (int i = 0; i < 60; i++)
            presenter.Present();
         check_order(presenter, "frame generation off from the start", false);
         set_setting("Luma.FrameGeneration.Provider", "Auto");
         set_setting("Luma.FrameGeneration.Enabled", "true");
         for (int i = 0; i < 60; i++)
            presenter.Present();
         check_order(presenter, "turned on without a restart", false);
         check_restart("its status");
         if (const HMODULE reshade = GetModuleHandleW(L"ReShade64.dll"))
         {
            ReShadeSeen seen;
            reinterpret_cast<ReShadeLayerGetSeen>(GetProcAddress(reshade, "GetSeen"))(&seen);
            Report(seen.texel != 0, "ReShade's layer gets the presents", "a texel is " + std::to_string(seen.texel));
         }
      }
      else if (later)
      {
         for (int i = 0; i < 60; i++)
            presenter.Present();
         printf("  before: %s\n", get_state());
         set_setting("Luma.FrameGeneration.Provider", mode == "laterdevice" ? "FSR FG" : "DLSS-G");
         set_setting("Luma.FrameGeneration.Enabled", "true");
         for (int i = 0; i < 60; i++)
            presenter.Present();
         check_restart("picked in the running app");
      }
      else
      {
         expect(presenter, "generation", on, window);
         check_order(presenter, "the images", true);
         set(false, true);
         expect(presenter, "turned off", off, window);
         check_order(presenter, "the images while it's off", false);
         set(true, true);
         expect(presenter, "turned on again", on, window);
         // Where NVIDIA's driver knows of DXVK, a present soon after the helper's end doesn't return, in one of the first five rounds
         for (int i = 0; HAS_HELPER && i < 10; i++)
         {
            set(false, true);
            expect(presenter, "turned off, many times", off, window);
            for (int j = 0; j < 60; j++)
               presenter.Present();
            set(true, true);
            expect(presenter, "turned on, many times", on, window);
         }
         presenter.Resize(800, 450);
         expect(presenter, "a new size", on, window);
         set(false, true);
         presenter.Resize(720, 400);
         expect(presenter, "a new size while it's off", off, window);
         set(true, true);
         presenter.Resize(640, 360);
         expect(presenter, "a new size as it's turned on", on, window);
         for (int i = 0; i < 6; i++) // DXVK makes another swapchain for each, in the middle of the frames
         {
            presenter.interval = i % 2;
            for (int j = 0; j < 5; j++)
               presenter.Present();
         }
         presenter.interval = 0;
         expect(presenter, "without VSync", on, window);
         check_order(presenter, "the images without VSync", true);
         presenter.interval = 1;
         expect(presenter, "with VSync again", on, window);
         for (int i = 0; i < 8; i++) // Within the frames DXVK and the SDK have yet to present
         {
            set(i % 2 != 0, true);
            presenter.Present();
         }
         expect(presenter, "after some quick switches", on, window);
         TakeFocus(other_window);
         const std::string paused = "presenting 1 frames with hudless and ui";
         expect(presenter, "the focus on another window of the app", HAS_HELPER ? paused : on, other_window); // As on D3D
         const HWND taskbar = FindWindowW(L"Shell_TrayWnd", nullptr);
         TakeFocus(taskbar);
         expect(presenter, "without the focus", any_device && !HAS_HELPER ? on : paused, taskbar); // Streamline pauses by itself
         presenter.Resize(800, 450);
         TakeFocus(window);
         expect(presenter, "with the focus, and a new size meanwhile", on, window);
         presenter.DestroySwapchain();
         presenter.CreateSwapchain(640, 360, false);
         expect(presenter, "another swapchain, whose latency DXVK keeps", on, window);
         check_order(presenter, "its images", true);
         presenter.longest_ms = 0;
         std::map<std::string, int> states;
         for (int i = 0; i < 120; i++)
         {
            presenter.Present();
            states[get_state()]++;
         }
         for (const auto& [state, count] : states)
            printf("  %d presents: %s\n", count, state.c_str());
         Report(presenter.longest_ms < 150, "the longest of 120 presents", std::to_string(presenter.longest_ms) + " ms");
      }
      check_environment("nor after its swapchains");
      LayerCounts counts;
      get_counts(&counts);
      printf("  %u presents, %u of them with an ID\n", counts.presents, counts.identified_presents);
      printf("ready\n");
      fflush(stdout);
      while (!quit)
         presenter.Present();
      step = "the end of the device";
      presenter.DestroySwapchain();
      if (switch_frames != 0)
         set_messenger(nullptr);
   }
   if (mode == "output")
   {
      // The driver's swapchain is in SDR. DXVK's next one tries DXGI again, but not after three failures.
      {
         Presenter presenter(window);
         load_layer(); // It goes with the last instance
         presenter.CreateSwapchain(640, 360, true);
         check_order(presenter, "another device", false);
         DxgiCapture::refuses_creation = true;
         presenter.Resize(800, 450);
         is_through_dxgi = false;
         check_order(presenter, "where DXGI refuses a swapchain", false);
         DxgiCapture::refuses_creation = false;
         presenter.Resize(720, 400);
         is_through_dxgi = true;
         check_order(presenter, "where DXGI makes one again", false);
      }
      if (output == "SDR")
      {
         Presenter presenter(window);
         load_layer();
         const auto remove_device = [&](uint32_t next_width, uint32_t next_height) {
            Sleep(200); // DXVK presents the last frame on a thread of its own
            if (!DxgiCapture::RemoveDevice())
               Fail("RemoveDevice", 0);
            presenter.DestroySwapchain(); // It would present once more before it makes a resized one
            presenter.CreateSwapchain(next_width, next_height, false);
         };
         presenter.CreateSwapchain(640, 360, false);
         check_order(presenter, "before its D3D12 device is removed", false);
         remove_device(800, 450);
         check_order(presenter, "another swapchain after its D3D12 device was removed", false);
         DxgiCapture::stalls_next = true;
         check_longest(presenter, "a D3D12 queue that stands still", 5000);
         check_order(presenter, "after the queue that stands still", false);
         if (DxgiCapture::stalls_next)
            Fail("no queue stood still", 0);
         remove_device(640, 360);
         is_through_dxgi = false;
         check_order(presenter, "after its D3D12 device was removed as the third failure", false);
         is_through_dxgi = true;
      }
      if (output == "SDR")
      {
         Presenter presenter(window);
         load_layer();
         presenter.CreateSwapchain(640, 360, true);
         check_order(presenter, "a third device", false);
         for (int i = 0; i < 3; i++)
         {
            DxgiCapture::LoseDevice();
            check_longest(presenter, "a lost D3D12 device, many times", 2500);
            DxgiCapture::outcome = DxgiCapture::Outcome::Real;
         }
         is_through_dxgi = false;
         check_order(presenter, "after three lost D3D12 devices", false);
         presenter.Resize(720, 400);
         check_order(presenter, "the driver's swapchain stays", false);
      }
   }
   else if (any_device || mode == "dlssg" || later)
   {
      Presenter presenter(window);
      load_layer();
      presenter.CreateSwapchain(640, 360, true);
      if (mode == "later")
      {
         for (int i = 0; i < 60; i++)
            presenter.Present();
         check_restart("another device of the same instance");
      }
      else if (any_device || later)
         expect(presenter, "another device", on, window);
      else
      {
         for (int i = 0; i < 60; i++)
            presenter.Present();
         const std::string state = get_state();
         Report(state.starts_with("no provider"), "another device", state); // Streamline has one per process. The reason is the last provider's Auto tried.
      }
      check_order(presenter, "the other device's images", any_device || mode == "laterdevice");
   }
   printf("%d failures\n", failures);
   fflush(stdout);
   ExitProcess(failures);
}
