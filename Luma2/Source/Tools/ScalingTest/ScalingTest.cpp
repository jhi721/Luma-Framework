// Runs the scaled mirrors (Resources/D3D11, Resources/D3D12: Scaling::Mode::ResourcesAndViewports) on WARP: the game's textures, binds and
// draws go through the calls Core's hooks make, then the targets a draw has are checked. The sizes Vulkan images are made in (Resources/Vulkan)
// are compared with those of D3D12's mirrors, without a Vulkan device. Core's services are the stubs below, so no hook,
// window or GPU is needed. "Run.cmd" builds it for x64 and Win32 and runs it. The exit code is the failure count.

#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Display/Swapchain.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Effects/MotionVectors/Vulkan/VulkanMotionVectorsModule.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Resources/D3D11/D3D11Mirrors.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/ResourceChains.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourceScaling.hpp"
#include "Resources/ResourceUpgrades.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Resources/Vulkan/VulkanScaling.hpp"
#include "Resources/Vulkan/VulkanUpgrades.hpp"
#include "Resources/Vulkan/VulkanUpgradesState.hpp"
#include "Settings/Settings.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Shaders/ShaderContainer.hpp"
#include "Shaders/ShaderDxvkBindings.hpp"
#include "System/JobQueue.hpp"
#include "System/Paths.hpp"
#include "Utils/Files.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

using namespace Luma;
using Math::uint2;
using Microsoft::WRL::ComPtr;
namespace Mirrors = Resources::Mirrors;
namespace Scaling = Resources::Scaling;

namespace {
constexpr uint2 RENDER = {64, 32};
constexpr uint2 OUTPUT = {128, 64};
constexpr uint32_t SEED = 0x5EED, OTHER = 0x07E4;
// The rules' format, one they don't have, and one a chain can't upgrade
constexpr DXGI_FORMAT RULE = DXGI_FORMAT_R8G8B8A8_UNORM, PLAIN = DXGI_FORMAT_R10G10B10A2_UNORM, NARROW = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT UPGRADED = DXGI_FORMAT_R16G16B16A16_FLOAT;

uint64_t frame = 1;
uint2 render = RENDER, output = OUTPUT; // What the frame has
Shaders::Database::Shader shader; // The bound pixel shader
Shaders::Variants::D3D11::BoundShaders bound_shaders;
Shaders::Database::D3D12::Pipeline pipeline;
int failures = 0;

#define CHECK(condition) Check(bool(condition), #condition, __LINE__)

void Check(bool condition, const char* text, int line)
{
   if (condition)
      return;
   std::printf("FAIL line %d: %s\n", line, text);
   failures++;
}

void CheckResult(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   std::printf("%s failed (0x%08lX)\n", what, result);
   std::exit(1);
}

struct Target
{
   uint2 size = {};
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

   bool operator==(const Target&) const = default;
};
} // namespace

// ---- Core's services ----

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   if (level >= Level::Warning)
      std::printf("log: %.*s\n", int(message.size()), message.data());
}

void Notifications::Post(Kind, std::string, Duration) {}

bool Settings::IsEnabled() { return true; }

bool Settings::ChangedSinceLaunch(const Setting&) { return false; }

bool Settings::Register(std::span<const Setting>, Kind) { return true; }

void Settings::AddChangeListener(ChangeListener) {}

bool Settings::SetDefault(std::string_view, const Value&) { return true; }

DeviceData* Devices::Find(Device) { return nullptr; }

Resolutions Devices::DefaultResolutions() { return {.output = output, .render = render, .previous_render = render, .swapchain = output, .display = output}; }

Resolutions DeviceData::GetResolutions() const { return Devices::DefaultResolutions(); }

ApiSet Game::Registry::GetSupportedApis() { return {Api::D3D11, Api::D3D12}; }

bool Game::Registry::HasSupportedApi(ApiSet apis) { return GetSupportedApis().Intersects(apis); }

Display::Swapchain::Mode Display::Swapchain::GetMode() { return Mode::Mirror; }

bool Display::Swapchain::UpgradesBuffer() { return true; }

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

const void* DeviceProxy::GetDeviceKey(Device device) { return GetRawDeviceKey(device); }
} // namespace Hooks

namespace Shaders {
uint64_t GetFrame() { return frame; }

const Variants::D3D11::BoundShaders* Variants::D3D11::GetBoundShaders(ID3D11DeviceContext*) { return &bound_shaders; }

Variants::D3D12::BoundPipeline Variants::D3D12::GetBoundPipeline(ID3D12GraphicsCommandList*) { return {.tracked = &pipeline}; }

uint32_t DxvkBindings::GetKeyHash(uint32_t) { return 0; }
} // namespace Shaders

// Vulkan's: no command is recorded
std::filesystem::path System::Paths::GetCache() { return {}; }

void System::Jobs::Queue(std::string, std::function<void()>, std::function<Outcome()>, Priority) {}

std::error_code Utils::Files::WriteAtomically(const std::filesystem::path&, std::span<const char>) { return {}; }

bool Shaders::Container::Declares(const Bindings&, BindingType, uint32_t, uint32_t) { return false; }

std::shared_ptr<Hooks::Vulkan::DeviceDispatch> Hooks::Vulkan::FindDevice(const void*) { return nullptr; }

namespace Effects {
bool MotionVectors::Vulkan::IsConfigured() { return false; }

Math::float2 MotionVectors::Vulkan::GetJitter(const Tracking::Vulkan::CommandBuffer&) { return {}; }
} // namespace Effects

namespace Tracking {
namespace Vulkan {
CommandBuffer* FindCommandBuffer(const DeviceDispatch&, VkCommandBuffer) { return nullptr; }

bool AreInMemory(const BoundDescriptors&) { return false; }

BoundDescriptors GetBound(const CommandBuffer::State&, bool) { return {}; }

void VisitDescriptors(const Objects&, const BoundDescriptors&, ShaderStage, std::optional<uint32_t>, const std::function<void(const Visited&)>&) {}
} // namespace Vulkan
} // namespace Tracking

namespace Resources {
namespace Upgrade {
namespace Vulkan {
Image::~Image() {}

Counters& GetCounters()
{
   static Counters counters;
   return counters;
}

void LogOnce(DeviceState&, std::string) {}

Recording* FindRecording(DeviceState&, VkCommandBuffer) { return nullptr; }

Math::float2 GetPassScale(const DeviceDispatch&, VkCommandBuffer) { return UNSCALED; }

TextureInfo Describe(const Image& image, VkFormat format)
{
   return {.dimension = Dimension::Texture2D, .width = image.extent.width, .height = image.extent.height, .depth_or_layers = image.layers, .format = Utils::Format::Vulkan::ToDXGI(format), .render_target = true, .gpu_only = true};
}
} // namespace Vulkan
} // namespace Upgrade

bool Samplers::IsNeeded() { return false; }

const Samplers::Options& Samplers::GetOptions()
{
   static const Options options;
   return options;
}

float Samplers::GetLodBiasOffset(Device) { return 0.f; }

uint32_t Samplers::GetGeneration(Device) { return 0; }

ID3D12DescriptorHeap* Database::D3D12::GetBoundHeap(ID3D12GraphicsCommandList*) { return nullptr; }

std::optional<Descriptors::D3D12::Descriptor> Descriptors::D3D12::Read(D3D12_CPU_DESCRIPTOR_HANDLE) { return std::nullopt; }

std::optional<HeapTail::D3D12::RingRange> HeapTail::D3D12::AllocateRing(ID3D12GraphicsCommandList*, ID3D12DescriptorHeap*, uint32_t) { return std::nullopt; }

namespace Allocator {
D3D11::Transient::~Transient() {}

D3D11::Transient& D3D11::Transient::operator=(Transient&&) noexcept { return *this; }

D3D11::Transient D3D11::AcquireTransient(ID3D11Device*, const D3D11_TEXTURE2D_DESC&) { return {}; }

D3D12::Transient D3D12::AcquireTransient(ID3D12GraphicsCommandList*, const D3D12_RESOURCE_DESC&, D3D12_RESOURCE_STATES) { return {}; }

void D3D12::Transient::SetState(D3D12_RESOURCE_STATES) {}

void D3D12::Transient::Transition(ID3D12GraphicsCommandList*, D3D12_RESOURCE_STATES) {}
} // namespace Allocator
} // namespace Resources

namespace Draw {
bool D3D11::Copy(ID3D11DeviceContext*, ID3D11ShaderResourceView*, ID3D11RenderTargetView*, CopyOptions) { return false; }

bool D3D11::Scale(ID3D11DeviceContext*, ID3D11ShaderResourceView*, ID3D11RenderTargetView*, CopyOptions) { return false; }

bool D3D12::Copy(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*, const CopyOptions&) { return false; }

bool D3D12::Scale(ID3D12GraphicsCommandList*, ID3D12Resource*, ID3D12Resource*, const CopyOptions&) { return false; }

void D3D12::RecordViewports(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT*) {}

void D3D12::RecordScissorRects(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT*) {}
} // namespace Draw
} // namespace Luma

namespace {
// ---- D3D11: the game's calls, with what Core's detours do in them ----

struct D3D11Game
{
   using Texture = ComPtr<ID3D11RenderTargetView>;

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;

   D3D11Game()
   {
      CheckResult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "D3D11CreateDevice");
      constexpr std::string_view SOURCE = "float4 VS(uint i : SV_VertexID) : SV_Position { return float4(i == 1 ? 3 : -1, i == 2 ? -3 : 1, 0, 1); }"
                                          "void PS(out float4 a : SV_Target0, out float4 b : SV_Target1) { a = b = 1; }";
      ComPtr<ID3DBlob> vs, ps;
      CheckResult(D3DCompile(SOURCE.data(), SOURCE.size(), nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr), "VS");
      CheckResult(D3DCompile(SOURCE.data(), SOURCE.size(), nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr), "PS");
      ComPtr<ID3D11VertexShader> vertex_shader;
      ComPtr<ID3D11PixelShader> pixel_shader;
      CheckResult(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex_shader), "CreateVertexShader");
      CheckResult(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel_shader), "CreatePixelShader");
      context->VSSetShader(vertex_shader.Get(), nullptr, 0);
      context->PSSetShader(pixel_shader.Get(), nullptr, 0);
      context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   }

   ~D3D11Game()
   {
      context->ClearState();
      context->Flush(); // The textures the case released are destroyed now
      Mirrors::ReleaseDeviceObjects(device.Get());
      Scaling::DestroyDeviceState(device.Get());
   }

   // `slices`: with more than one, a texture that is never scaled
   Texture Create(DXGI_FORMAT format, UINT slices = 1, bool back_buffer = false)
   {
      const D3D11_TEXTURE2D_DESC1 desc = {.Width = RENDER.x, .Height = RENDER.y, .MipLevels = 1, .ArraySize = slices, .Format = format, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_RENDER_TARGET};
      const D3D11_TEXTURE2D_DESC desc0 = {desc.Width, desc.Height, desc.MipLevels, desc.ArraySize, desc.Format, desc.SampleDesc, desc.Usage, desc.BindFlags};
      ComPtr<ID3D11Texture2D> texture;
      CheckResult(device->CreateTexture2D(&desc0, nullptr, &texture), "CreateTexture2D");
      Mirrors::D3D11::UpgradeTexture(device.Get(), desc, nullptr, texture.Get(), back_buffer);
      D3D11_RENDER_TARGET_VIEW_DESC1 view_desc = {.Format = format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D}, game_desc;
      if (slices > 1)
      {
         view_desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
         view_desc.Texture2DArray = {.ArraySize = 1};
      }
      ComPtr<ID3D11Device3> device3;
      ComPtr<ID3D11RenderTargetView1> view;
      CheckResult(device.As(&device3), "ID3D11Device3");
      CheckResult(device3->CreateRenderTargetView1(texture.Get(), &view_desc, &view), "CreateRenderTargetView1");
      Mirrors::D3D11::UpgradeView(device.Get(), texture.Get(), &view_desc, view.Get(), game_desc);
      return view;
   }

   Target Describe(ID3D11RenderTargetView* view)
   {
      ComPtr<ID3D11Resource> resource;
      ComPtr<ID3D11Texture2D> texture;
      view->GetResource(&resource);
      CheckResult(resource.As(&texture), "ID3D11Texture2D");
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      return {{desc.Width, desc.Height}, desc.Format};
   }

   Target GetMirror(const Texture& target)
   {
      ComPtr<ID3D11Resource> resource;
      target->GetResource(&resource);
      const std::optional<Mirrors::MirrorSummary> mirror = Mirrors::FindMirrorSummary(resource.Get());
      return mirror ? Target{{mirror->mirror_info.width, mirror->mirror_info.height}, mirror->mirror_info.format} : Target{};
   }

   // What the draw had as targets, all of each covered. Always bound again, as a game does.
   std::vector<Target> Draw(uint32_t hash, const std::vector<Texture>& targets)
   {
      std::array<ID3D11RenderTargetView*, 8> views = {};
      for (size_t i = 0; i < targets.size(); i++)
         views[i] = targets[i].Get();
      Mirrors::D3D11::SwapViews(views.data(), UINT(targets.size()));
      context->OMSetRenderTargets(UINT(targets.size()), views.data(), nullptr);
      const D3D11_VIEWPORT viewport = {0.f, 0.f, float(RENDER.x), float(RENDER.y), 0.f, 1.f};
      context->RSSetViewports(1, &viewport);
      Mirrors::BindViewports(context.Get(), 1, &viewport);
      shader.hash = hash;
      Mirrors::PrepareDrawOrDispatch(context.Get(), false);
      std::array<ComPtr<ID3D11RenderTargetView>, 8> bound;
      context->OMGetRenderTargets(8, bound[0].GetAddressOf(), nullptr);
      constexpr FLOAT BLACK[4] = {};
      std::vector<Target> drawn;
      for (size_t i = 0; i < targets.size(); i++)
      {
         context->ClearRenderTargetView(bound[i].Get(), BLACK);
         drawn.push_back(Describe(bound[i].Get()));
      }
      context->Draw(3, 0);
      Mirrors::FinishDrawOrDispatch(context.Get(), false);
      for (size_t i = 0; i < targets.size(); i++)
         CHECK(IsCovered(bound[i].Get()));
      return drawn;
   }

   // The last pixel was drawn
   bool IsCovered(ID3D11RenderTargetView* view)
   {
      ComPtr<ID3D11Resource> resource;
      ComPtr<ID3D11Texture2D> texture, copy;
      view->GetResource(&resource);
      CheckResult(resource.As(&texture), "ID3D11Texture2D");
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      const D3D11_BOX box = {desc.Width - 1, desc.Height - 1, 0, desc.Width, desc.Height, 1};
      desc = {1, 1, 1, 1, desc.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
      CheckResult(device->CreateTexture2D(&desc, nullptr, &copy), "CreateTexture2D");
      context->CopySubresourceRegion(copy.Get(), 0, 0, 0, 0, texture.Get(), 0, &box);
      D3D11_MAPPED_SUBRESOURCE mapped;
      CheckResult(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map");
      const bool covered = *static_cast<const uint8_t*>(mapped.pData) != 0 || static_cast<const uint8_t*>(mapped.pData)[1] != 0;
      context->Unmap(copy.Get(), 0);
      return covered;
   }

   // The mirrors its draw needs are there at once
   std::vector<Target> DrawScaled(const std::vector<Texture>& targets) { return Draw(SEED, targets); }

   void Present()
   {
      frame++;
      Mirrors::FlushFrame(device.Get());
   }
};

// ---- D3D12: nothing is executed, the targets and the viewport recorded in the list are enough ----

struct D3D12Game
{
   struct Texture
   {
      ComPtr<ID3D12Resource> resource;
      D3D12_CPU_DESCRIPTOR_HANDLE view = {};
   };

   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   ComPtr<ID3D12DescriptorHeap> heap;
   UINT views = 0;

   D3D12Game()
   {
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter> adapter;
      CheckResult(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
      CheckResult(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
      CheckResult(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
      CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
      CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
      const D3D12_DESCRIPTOR_HEAP_DESC desc = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV, .NumDescriptors = 64};
      CheckResult(device->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
      Mirrors::D3D12::TrackHeap(device.Get(), heap.Get(), desc);
   }

   ~D3D12Game()
   {
      list->Close();
      Mirrors::ReleaseDeviceObjects(device.Get());
      Scaling::DestroyDeviceState(device.Get());
   }

   Texture Create(DXGI_FORMAT format, UINT16 slices = 1, bool back_buffer = false, uint2 size = RENDER)
   {
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = size.x, .Height = size.y, .DepthOrArraySize = slices, .MipLevels = 1, .Format = format, .SampleDesc = {1, 0}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      Texture texture = {.view = heap->GetCPUDescriptorHandleForHeapStart()};
      CheckResult(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texture.resource)), "CreateCommittedResource");
      Mirrors::D3D12::UpgradeResource(device.Get(), texture.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, false, back_buffer);
      texture.view.ptr += SIZE_T(views++) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      D3D12_RENDER_TARGET_VIEW_DESC view_desc = {.Format = format, .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D};
      if (slices > 1)
      {
         view_desc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
         view_desc.Texture2DArray = {.ArraySize = 1};
      }
      device->CreateRenderTargetView(texture.resource.Get(), &view_desc, texture.view);
      Mirrors::D3D12::TrackView(device.Get(), texture.view, Mirrors::D3D12::ViewKind::RenderTarget, texture.resource.Get(), &view_desc, true);
      return texture;
   }

   Target GetMirror(const Texture& target)
   {
      const std::optional<Mirrors::MirrorSummary> mirror = Mirrors::FindMirrorSummary(target.resource.Get());
      return mirror && !mirror->pending ? Target{{mirror->mirror_info.width, mirror->mirror_info.height}, mirror->mirror_info.format} : Target{};
   }

   // What the seed's target of that size is scaled to
   uint2 GetScaledSize(uint2 size)
   {
      const Texture target = Create(PLAIN, 1, false, size);
      const D3D12_CPU_DESCRIPTOR_HANDLE* bound = nullptr;
      for (int i = 0; i < 2; i++)
      {
         Scaling::Begin(device.Get());
         bound = &target.view;
         const D3D12_CPU_DESCRIPTOR_HANDLE* depth = nullptr;
         BOOL single_range = FALSE;
         Mirrors::D3D12::BindRenderTargets(list.Get(), 1, bound, single_range, depth, true);
         shader.hash = SEED;
         Mirrors::PrepareDrawOrDispatch(list.Get(), false);
         Mirrors::FinishDrawOrDispatch(list.Get(), false);
         if (i == 0)
            Present();
      }
      const D3D12_RESOURCE_DESC desc = Mirrors::D3D12::GetDescriptorResource(*bound)->GetDesc();
      return {uint32_t(desc.Width), desc.Height};
   }

   std::vector<Target> Draw(uint32_t hash, const std::vector<Texture>& targets)
   {
      std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> handles;
      for (const Texture& target : targets)
         handles.push_back(target.view);
      const D3D12_CPU_DESCRIPTOR_HANDLE* bound = handles.data();
      const D3D12_CPU_DESCRIPTOR_HANDLE* depth = nullptr;
      BOOL single_range = FALSE;
      Mirrors::D3D12::BindRenderTargets(list.Get(), UINT(handles.size()), bound, single_range, depth, true);
      std::vector<Target> drawn;
      for (size_t i = 0; i < targets.size(); i++)
      {
         const D3D12_RESOURCE_DESC desc = Mirrors::D3D12::GetDescriptorResource(bound[i])->GetDesc();
         drawn.push_back({{uint32_t(desc.Width), desc.Height}, desc.Format});
      }
      const D3D12_VIEWPORT viewport = {0.f, 0.f, float(RENDER.x), float(RENDER.y), 0.f, 1.f};
      const D3D12_VIEWPORT* viewports = &viewport;
      UINT count = 1;
      Mirrors::BindViewports(list.Get(), count, viewports);
      shader.hash = hash;
      Mirrors::PrepareDrawOrDispatch(list.Get(), false);
      const std::optional<Mirrors::D3D12::ListScalingSnapshot> scaling = Mirrors::D3D12::GetListScalingSnapshot(list.Get());
      CHECK(scaling && scaling->viewports_scaled == (drawn.front().size == OUTPUT));
      Mirrors::FinishDrawOrDispatch(list.Get(), false);
      return drawn;
   }

   // The mirrors its draw asked for are made at the present
   std::vector<Target> DrawScaled(const std::vector<Texture>& targets)
   {
      Draw(SEED, targets);
      Present();
      Scaling::Begin(device.Get());
      return Draw(SEED, targets);
   }

   void Present()
   {
      frame++;
      Mirrors::FlushFrame(device.Get());
   }
};

// ---- The cases ----

template <typename Game>
void TestRuleMirrors()
{
   Game game;
   const auto scene = game.Create(RULE);
   CHECK(game.GetMirror(scene) == (Target{RENDER, UPGRADED}));
   CHECK(game.Draw(OTHER, {scene}) == (std::vector<Target>{{RENDER, UPGRADED}}));

   // The rule's mirror gives way to a scaled one
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene}) == (std::vector<Target>{{OUTPUT, UPGRADED}}));
   CHECK(Scaling::GetStats(game.device.Get()).scaled_mirrors == 1 && Mirrors::GetStats().mirrors == 1);
   CHECK(game.Draw(OTHER, {scene}) == (std::vector<Target>{{OUTPUT, UPGRADED}}));

   // Dropped with the frame's scaling (Final Fantasy XV, each frame): the mirror isn't made again until something needs it
   Scaling::End(game.device.Get());
   Mirrors::InvalidateScaledMirrors(game.device.Get(), false);
   CHECK(game.GetMirror(scene) == Target{});
   if constexpr (std::is_same_v<Game, D3D11Game>)
   {
      CHECK(game.Draw(OTHER, {scene}) == (std::vector<Target>{{RENDER, UPGRADED}}));
      Scaling::Begin(game.device.Get());
      CHECK(game.DrawScaled({scene}) == (std::vector<Target>{{OUTPUT, UPGRADED}}));
      Mirrors::InvalidateScaledMirrors(game.device.Get(), false);
      CHECK(game.GetMirror(scene) == Target{});
   }

   // A frame without scaling brings it back
   game.Present();
   game.Present();
   CHECK(game.GetMirror(scene) == (Target{RENDER, UPGRADED}));
   CHECK(game.Draw(OTHER, {scene}) == (std::vector<Target>{{RENDER, UPGRADED}}));
   CHECK(Scaling::GetStats(game.device.Get()).scaled_mirrors == 0 && Mirrors::GetStats().mirrors == 1);
}

template <typename Game>
void TestBackBuffer()
{
   // Luma's back buffer has a mirror without a rule for it: it comes back too
   Game game;
   const auto buffer = game.Create(PLAIN, 1, true);
   CHECK(game.GetMirror(buffer) == (Target{RENDER, UPGRADED}));
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({buffer}) == (std::vector<Target>{{OUTPUT, UPGRADED}}));
   Mirrors::InvalidateScaledMirrors(game.device.Get());
   CHECK(game.GetMirror(buffer) == (Target{RENDER, UPGRADED}));
}

template <typename Game>
void TestMultipleTargets()
{
   Game game;
   const auto scene = game.Create(PLAIN), velocity = game.Create(NARROW), layers = game.Create(NARROW, 2);
   CHECK(game.GetMirror(scene) == Target{} && game.GetMirror(velocity) == Target{});

   // A target the seed doesn't name can't be scaled: none is, the seed's still gets its format
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene, layers}) == (std::vector<Target>{{RENDER, UPGRADED}, {RENDER, NARROW}}));

   // One that can is, in its own format
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene, velocity}) == (std::vector<Target>{{OUTPUT, UPGRADED}, {OUTPUT, NARROW}}));

   // Scaled ones bound with one that isn't: the game's, of one size
   CHECK(game.Draw(OTHER, {scene, layers})[0].size == RENDER);
   CHECK(game.Draw(OTHER, {scene, velocity}) == (std::vector<Target>{{OUTPUT, UPGRADED}, {OUTPUT, NARROW}}));
}

template <typename Game>
void Run(const char* api)
{
   std::printf("%s\n", api);
   TestRuleMirrors<Game>();
   TestBackBuffer<Game>();
   TestMultipleTargets<Game>();
}

// ---- Vulkan: what the images made like one a seed drew to get, with the rules D3D12's mirrors have ----

namespace Upgrade = Resources::Upgrade::Vulkan;

struct VulkanGame
{
   Hooks::Vulkan::DeviceDispatch dispatch;

   VulkanGame()
   {
      dispatch.upgrades = std::make_shared<Upgrade::DeviceState>();
      Upgrade::PrepareScaling(*dispatch.upgrades);
   }

   // `kind`: how else the images differ
   static VkImageCreateInfo GetInfo(uint2 size, uint32_t kind)
   {
      return {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = VK_IMAGE_TYPE_2D,
         .format = VK_FORMAT_A2B10G10R10_UNORM_PACK32,
         .extent = {size.x, size.y, 1},
         .mipLevels = kind,
         .arrayLayers = 1,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
   }

   void Learn(uint2 size, uint32_t kind)
   {
      dispatch.upgrades->swapchain_size = VkExtent2D{output.x, output.y};
      const VkImageCreateInfo info = GetInfo(size, kind);
      auto image = std::make_shared<Upgrade::Image>();
      image->type = info.imageType;
      image->extent = image->game_extent = info.extent;
      image->layers = info.arrayLayers;
      image->mips = info.mipLevels;
      image->samples = info.samples;
      image->format = {info.format, info.format};
      image->usage = image->game_usage = info.usage;
      image->tiling = info.tiling;
      Upgrade::LearnScale(dispatch, *dispatch.upgrades, *image, {Resources::Chains::OriginKind::Seed, SEED});
   }

   uint2 GetScaledSize(uint2 size, uint32_t kind)
   {
      dispatch.upgrades->swapchain_size = VkExtent2D{output.x, output.y};
      const std::optional<Upgrade::ScaledSize> scaled = Upgrade::FindScaledSize(dispatch, GetInfo(size, kind));
      return scaled ? scaled->size : size;
   }
};

void TestVulkanSizes()
{
   std::printf("Vulkan\n");
   VulkanGame vulkan;
   uint32_t kind = 1;
   const auto round = [](uint2 of, double scale, double (*rounded)(double)) { return uint2{uint32_t(rounded(of.x * scale)), uint32_t(rounded(of.y * scale))}; };
   const auto half_up = [](double value) { return std::floor(value + 0.5); };
   const auto compare = [&](uint2 size, uint32_t of_kind) {
      D3D12Game d3d12;
      const uint2 wanted = d3d12.GetScaledSize(size), got = vulkan.GetScaledSize(size, of_kind);
      if (got == wanted)
         return got != size;
      std::printf("FAIL %ux%u, %ux%u to %ux%u: %ux%u, D3D12's is %ux%u\n", size.x, size.y, render.x, render.y, output.x, output.y, got.x, got.y, wanted.x, wanted.y);
      failures++;
      return false;
   };
   uint32_t scaled = 0, cases = 0;
   for (const uint2 to : {uint2{256, 144}, uint2{344, 144}, uint2{150, 200}})
   {
      output = to;
      // The render resolution, half and a quarter of it as games round them, and what no chain can have
      for (const double part : {1.0, 0.5, 0.25})
      {
         for (double (*rounded)(double) : {static_cast<double (*)(double)>(std::floor), static_cast<double (*)(double)>(std::ceil)})
         {
            render = round(output, 0.5, half_up);
            const uint32_t made = kind++;
            vulkan.Learn(round(render, part, rounded), made);
            // Then the game's scale changes
            for (const double scale : {0.5, 1.0 / 1.5, 0.77, 1.0})
            {
               render = round(output, scale, half_up);
               scaled += compare(round(render, part, rounded), made);
               cases++;
            }
         }
      }
      render = round(output, 0.5, half_up);
      for (const uint2 size : {uint2{64, 64}, output, uint2{1, 1}, uint2{render.x, render.y / 2}})
      {
         const uint32_t made = kind++;
         vulkan.Learn(size, made);
         CHECK(!compare(size, made));
      }
   }
   CHECK(cases == 72 && scaled == 54);

   // Another output with the same render resolution
   output = {256, 144}, render = {128, 72};
   vulkan.Learn(render, kind);
   output = {192, 108};
   CHECK(compare(render, kind));
   render = RENDER, output = OUTPUT;

   // Pixels: as Direct3D's, with what only Vulkan has
   const Math::float2 scale = {1.5f, 2.f};
   for (const Scaling::Rect& rect : {Scaling::Rect{0, 0, 33, 17}, Scaling::Rect{3, 5, 64, 32}})
   {
      const Scaling::Rect wanted = Scaling::RescaleRect(rect, scale);
      const VkRect2D got = Scaling::Vulkan::Rescale(VkRect2D{{rect.left, rect.top}, {uint32_t(rect.right - rect.left), uint32_t(rect.bottom - rect.top)}}, scale);
      CHECK(got.offset.x == wanted.left && got.offset.y == wanted.top && got.offset.x + int32_t(got.extent.width) == wanted.right && got.offset.y + int32_t(got.extent.height) == wanted.bottom);
      const Scaling::Viewport viewport = Scaling::RescaleViewport({float(rect.left), float(rect.top), float(rect.right - rect.left), float(rect.bottom - rect.top), 0.25f, 0.75f}, scale);
      const VkViewport up = Scaling::Vulkan::Rescale(VkViewport{float(rect.left), float(rect.top), float(rect.right - rect.left), float(rect.bottom - rect.top), 0.25f, 0.75f}, scale);
      CHECK(up.x == viewport.x && up.y == viewport.y && up.width == viewport.width && up.height == viewport.height && up.minDepth == 0.25f && up.maxDepth == 0.75f);
      const VkViewport down = Scaling::Vulkan::Rescale(VkViewport{float(rect.left), float(rect.bottom), float(rect.right - rect.left), -float(rect.bottom - rect.top), 0.f, 1.f}, scale);
      CHECK(down.x == viewport.x && down.y == viewport.y + viewport.height && down.width == viewport.width && down.height == -viewport.height);
   }
   const VkRect2D largest = Scaling::Vulkan::Rescale(VkRect2D{{0, 0}, {INT32_MAX, INT32_MAX}}, scale);
   CHECK(largest.extent.width >= 32768 && largest.extent.width <= INT32_MAX && largest.extent.height >= 32768 && largest.extent.height <= INT32_MAX);
   CHECK(Scaling::Vulkan::Rescale(VkViewport{0.f, 0.f, 1.f, 1.f, 0.f, 1.f}, {0.25f, 0.25f}).width >= 1.f);
}
} // namespace

int main()
{
   bound_shaders.shaders[size_t(ShaderStage::Pixel)] = &shader;
   pipeline.shaders[size_t(ShaderStage::Pixel)] = &shader;
   Resources::Upgrade::SetRules({.formats = {RULE}, .size_filters = Resources::Upgrade::SizeFilters::RenderResolution});
   Resources::Chains::SetOptions({.mode = Resources::Chains::Mode::DirectAndIndirect, .seeds = {{SEED, {.rtv_slots = {0}, .scale = true}}}});
   Scaling::SetOptions({.mode = Scaling::Mode::ResourcesAndViewports});
   Run<D3D11Game>("D3D11");
   Run<D3D12Game>("D3D12");
   TestVulkanSizes();
   std::printf("%d failed\n", failures);
   return failures;
}
