#include <format>
#include <string>
#include <string_view>
#include <utility>

#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Luma.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

#if DEVELOPMENT
#include "Trace/DebugDraw.hpp"
#include "Trace/FrameCapture.hpp"
#include "Trace/D3D12/D3D12Stats.hpp"
#include "Trace/Stats.hpp"
#include "Trace/Vulkan/VulkanResolve.hpp"

// What the trace, the debug draw and the statistics do that no call of a Vulkan app reaches: D3D's side, on WARP, and the overlay's
using namespace Luma;
using Microsoft::WRL::ComPtr;
using Trace::DebugDraw::PassTarget;
using Trace::DebugDraw::ViewMode;

namespace {
std::string errors;

void Expect(std::string_view name, bool condition, std::string_view found = {})
{
   if (!condition)
      errors += std::format("{}: {}\n", name, found);
}

template <typename Function>
Function Find(const wchar_t* dll, const char* name)
{
   const HMODULE module = LoadLibraryW(dll);
   return module ? reinterpret_cast<Function>(GetProcAddress(module, name)) : nullptr;
}

Trace::Capture::View MakeView(uint32_t slot, uint32_t space, std::string_view type = "Texture2D")
{
   Trace::Capture::View view = {.slot = slot, .space = space};
   view.resource.type = type;
   return view;
}

// The view the overlay's button picks of a call
void TestPickedViews()
{
   const auto expect = [](std::string_view name, const Trace::Capture::Event& event, bool keep_last, ViewMode mode, uint32_t slot, uint32_t space) {
      PassTarget target = {.shader_hash = 1};
      const bool picked = Trace::DebugDraw::PickView(event, keep_last, target);
      Expect(name, picked && target.mode == mode && target.slot == slot && target.space == space,
         std::format("picked {}, mode {}, slot {}, space {}", picked, uint32_t(target.mode), target.slot, target.space));
   };
   Trace::Capture::Event event = {.shader_resources = {MakeView(0, 0, "Buffer"), MakeView(1, 1), MakeView(1, 2), MakeView(4, 3)}};
   Trace::DebugDraw::SetPassTarget({.shader_hash = 1, .mode = ViewMode::ShaderResource, .slot = 1, .space = 2});
   expect("the last view's register space", event, true, ViewMode::ShaderResource, 1, 2);
   Trace::DebugDraw::SetPassTarget({.shader_hash = 1, .mode = ViewMode::ShaderResource, .slot = 1});
   expect("the last view's slot in another space", event, true, ViewMode::ShaderResource, 1, 1);
   Trace::DebugDraw::SetPassTarget({.shader_hash = 1, .mode = ViewMode::ShaderResource, .slot = 9});
   expect("the first texture", event, true, ViewMode::ShaderResource, 1, 1);
   event.unordered_access = {MakeView(2, 1)};
   expect("a written image before what's read", event, false, ViewMode::UnorderedAccess, 2, 1);
   event.depth_stencil_view = MakeView(0, 0);
   expect("the depth before it", event, false, ViewMode::Depth, 0, 0);
   event.render_targets = {MakeView(0, 0)};
   expect("the target first", event, false, ViewMode::RenderTarget, 0, 0);
   Trace::DebugDraw::Clear();
   PassTarget target;
   Expect("a call with buffers only", !Trace::DebugDraw::PickView({.shader_resources = {MakeView(0, 0, "Buffer")}}, false, target), "a view was picked");
}

// What a game's "MV Debug View" sets, and gives back
void TestMvView()
{
   using namespace Trace::DebugDraw;
   constexpr int32_t MASK = MV_VIEW_FIRST_MASK;
   const PassTarget vectors = {.luma_pass = "Vectors", .slot = 1}, compute = {.luma_pass = "Compute"}, mask = {.luma_pass = "Mask"}, other = {.luma_pass = "Other"};
   const auto expect = [](std::string_view name, bool kept, bool wanted_kept, const std::optional<PassTarget>& target, bool absolute, bool red_only, bool clears) {
      const Options options = GetOptions();
      Expect(name, kept == wanted_kept && GetPassTarget() == target && IsActive() == target.has_value() && options.do_abs == absolute && options.red_only == red_only && options.auto_clear_texture == clears,
         std::format("kept {}, target '{}', abs {}, red only {}, auto clear {}", kept, DescribeTarget(), options.do_abs, options.red_only, options.auto_clear_texture));
   };
   const Options before = GetOptions();
   Options user = before;
   user.red_only = true;
   user.do_abs = user.auto_clear_texture = false;
   SetOptions(user);
   expect("the view without its pass", ShowMvView(MV_VIEW_MOTION_VECTORS), true, std::nullopt, false, true, false);
   expect("the motion vectors", ShowMvView(MV_VIEW_MOTION_VECTORS, vectors), true, vectors, true, false, true);
   Options changed = GetOptions();
   changed.do_abs = false;
   changed.zoom_4x = true;
   SetOptions(changed);
   ShowMvView(MV_VIEW_MOTION_VECTORS, vectors);
   expect("an option the user changed", ShowMvView(MV_VIEW_MOTION_VECTORS), true, vectors, false, false, true);
   expect("the same view from another pass", ShowMvView(MV_VIEW_MOTION_VECTORS, compute), true, compute, false, false, true);
   expect("a mask nothing made", ShowMvView(MASK), true, std::nullopt, false, true, false);
   expect("a mask", ShowMvView(MASK, mask), true, mask, false, true, true);
   expect("the view off", ShowMvView(MV_VIEW_OFF), true, std::nullopt, false, true, false);
   Expect("an option that isn't the view's stays", GetOptions().zoom_4x);
   SetPassTarget(other);
   expect("another target while it's off", ShowMvView(MV_VIEW_OFF), true, other, false, true, false);
   ShowMvView(MV_VIEW_MOTION_VECTORS, vectors);
   SetPassTarget(other);
   expect("another target over it", ShowMvView(MV_VIEW_MOTION_VECTORS, vectors), false, other, false, true, false);
   expect("the view off after that", ShowMvView(MV_VIEW_OFF), true, other, false, true, false);
   ShowMvView(MV_VIEW_MOTION_VECTORS, vectors);
   SetTarget("0x10");
   Expect("a texture over it", !ShowMvView(MV_VIEW_MOTION_VECTORS, vectors) && GetTarget() == "0x10" && !GetOptions().do_abs, DescribeTarget());
   ShowMvView(MV_VIEW_OFF);
   ShowMvView(MV_VIEW_MOTION_VECTORS, vectors);
   Clear();
   expect("the debug draw stopped", ShowMvView(MV_VIEW_MOTION_VECTORS, vectors), false, std::nullopt, false, true, false);
   ShowMvView(MV_VIEW_OFF);
   SetOptions(before);
}

void TestPassInstances()
{
   using Trace::Capture::EventType;
   Trace::Capture::Frame frame;
   frame.events.push_back({.type = EventType::LumaPass, .thread = 1, .name = "Blur"});
   frame.events.push_back({.type = EventType::LumaPass, .thread = 2, .name = "Other"});
   frame.events.push_back({.type = EventType::Draw, .thread = 1, .name = "Blur"});
   frame.events.push_back({.type = EventType::LumaPass, .thread = 2, .name = "Blur"});
   frame.events.push_back({.type = EventType::LumaPass, .thread = 1, .name = "Blur"});
   const uint32_t all = Trace::Capture::GetNamedPassInstance(frame, 4, "Blur"), of_thread = Trace::Capture::GetNamedPassInstance(frame, 4, "Blur", 1);
   Expect("a Luma pass's run in the frame", all == 2 && of_thread == 1, std::format("{} of all threads', {} of its own", all, of_thread));
}

// D3D11 finds a view by its register: another space's isn't taken for it
void TestSpacesD3D11()
{
   const auto create = Find<PFN_D3D11_CREATE_DEVICE>(L"d3d11.dll", "D3D11CreateDevice");
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
   if (!create || FAILED(create(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context)))
      return Expect("a D3D11 device on WARP", false);
   const D3D11_TEXTURE2D_DESC desc = {.Width = 4, .Height = 4, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_SHADER_RESOURCE};
   ComPtr<ID3D11Texture2D> texture;
   ComPtr<ID3D11ShaderResourceView> view;
   if (FAILED(device->CreateTexture2D(&desc, nullptr, &texture)) || FAILED(device->CreateShaderResourceView(texture.Get(), nullptr, &view)))
      return Expect("a D3D11 texture", false);
   context->PSSetShaderResources(0, 1, view.GetAddressOf());
   for (const uint32_t space : {1u, 0u})
   {
      Trace::DebugDraw::SetPassTarget({.luma_pass = "Test", .mode = ViewMode::ShaderResource, .space = space});
      Trace::DebugDraw::CaptureLumaPassD3D11(context.Get(), "Test");
      const std::string problem = Trace::DebugDraw::GetProblem();
      const bool shown = Trace::DebugDraw::GetSnapshotInfo().valid;
      Expect(std::format("D3D11's register 0 for space {}", space), shown == (space == 0) && problem == (space == 0 ? "" : "D3D11 has no register spaces"),
         std::format("shown {}, problem '{}'", shown, problem));
   }
   Trace::DebugDraw::Clear();
   // The "MV Debug View" never shows an older frame's texture
   const auto show = [] { return Trace::DebugDraw::ShowMvView(Trace::DebugDraw::MV_VIEW_MOTION_VECTORS, PassTarget{.luma_pass = "Test", .mode = ViewMode::ShaderResource}); };
   show();
   Trace::DebugDraw::CaptureLumaPassD3D11(context.Get(), "Test");
   Trace::DebugDraw::ResetFrame();
   Expect("the view's texture, made in the frame", Trace::DebugDraw::GetSnapshotInfo().valid);
   show();
   Trace::DebugDraw::ResetFrame();
   Expect("the view after a frame without its pass", !Trace::DebugDraw::GetSnapshotInfo().valid && Trace::DebugDraw::IsActive());
   Trace::DebugDraw::ShowMvView(Trace::DebugDraw::MV_VIEW_OFF);
   Trace::DebugDraw::ReleaseD3D11(device.Get());
}

// A Vulkan game's, though the process has a D3D12 device too
void TestStats()
{
   const auto create_factory = Find<HRESULT(WINAPI*)(REFIID, void**)>(L"dxgi.dll", "CreateDXGIFactory1");
   const auto create = Find<PFN_D3D12_CREATE_DEVICE>(L"d3d12.dll", "D3D12CreateDevice");
   ComPtr<IDXGIFactory4> factory;
   ComPtr<IDXGIAdapter> adapter;
   ComPtr<ID3D12Device> device;
   if (!create_factory || !create || FAILED(create_factory(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))) ||
      FAILED(create(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
      return Expect("a D3D12 device on WARP", false);
   Trace::Stats::D3D12::RecordDevice(device.Get());
   const std::string name = Trace::Stats::Write().filename().string();
   Expect("the statistics of the game's API", name == "VulkanStats.json", name);
}

// Why a multisampled depth isn't resolved for a game of an old version: nothing is recorded
void TestDepthResolve(VkDevice device)
{
   const auto dispatch = Hooks::Vulkan::FindDevice(device);
   const auto instance = dispatch ? Hooks::Vulkan::FindInstance(dispatch->physical_device) : nullptr;
   if (!instance)
      return Expect("the device's instance", false);
   const uint32_t version = std::exchange(instance->api_version, VK_API_VERSION_1_1);
   const auto resolved = Trace::Readback::Vulkan::Resolve(*dispatch, VK_NULL_HANDLE,
      {.format = VK_FORMAT_D32_SFLOAT, .extent = {4, 4, 1}, .samples = VK_SAMPLE_COUNT_4_BIT}, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}, VK_IMAGE_LAYOUT_GENERAL);
   instance->api_version = version;
   Expect("the reason for a game of Vulkan 1.1", !resolved && resolved.error().ends_with("the game asks for an older one"), resolved ? "resolved" : resolved.error());
}
} // namespace
#endif

// What was wrong, a line each, on the presenting thread. Development builds only.
extern "C" __declspec(dllexport) const char* LumaTestTrace([[maybe_unused]] VkDevice device)
{
#if DEVELOPMENT
   errors.clear();
   TestPickedViews();
   TestMvView();
   TestPassInstances();
   TestSpacesD3D11();
   TestStats();
   TestDepthResolve(device);
   return errors.c_str();
#else
   return "";
#endif
}
