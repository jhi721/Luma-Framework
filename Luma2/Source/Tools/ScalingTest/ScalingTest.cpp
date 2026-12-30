// Runs the scaled mirrors (Resources/D3D11, Resources/D3D12: Scaling::Mode::ResourcesAndViewports) on WARP: the game's textures, binds and
// draws go through the calls Core's hooks make, then the targets a draw has are checked. The sizes Vulkan images are made in (Resources/Vulkan)
// are compared with those of D3D12's mirrors, without a Vulkan device. Core's services are the stubs below, so no hook,
// window or GPU is needed. "Run.cmd" builds it for x64 and Win32 and runs it. The exit code is the failure count.

#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <chrono>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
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
#include "Resources/D3D11/D3D11MirrorsInternal.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11Samplers.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12MirrorsInternal.hpp"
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
constexpr uint2 CUSTOM = {24, 24};
// The rules' format, one they don't have, and one a chain can't upgrade
constexpr DXGI_FORMAT RULE = DXGI_FORMAT_R8G8B8A8_UNORM, PLAIN = DXGI_FORMAT_R10G10B10A2_UNORM, NARROW = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT UPGRADED = DXGI_FORMAT_R16G16B16A16_FLOAT;

uint64_t frame = 1;
bool enabled = true; // Luma's settings
uint2 render = RENDER, output = OUTPUT; // What the frame has
Shaders::Database::Shader shader; // The bound pixel shader
Shaders::Variants::D3D11::BoundShaders bound_shaders;
Shaders::Database::D3D12::Pipeline pipeline;
int failures = 0;
float lod_bias_offset = 0.f;
uint32_t sampler_generation = 0;
std::function<void()> on_blit; // In the next D3D11 one
size_t d3d11_blits = 0;
std::vector<std::array<ID3D12Resource*, 2>> d3d12_blits; // Destination and source of each
Math::float2 d3d12_area; // Widths of the viewport and the scissor Luma set last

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

// `custom`: the size CUSTOM textures get
void SetRules(uint2 custom)
{
   Resources::Upgrade::SetRules({.formats = {RULE}, .size_filters = Resources::Upgrade::SizeFilters::RenderResolution, .custom_dimensions = {{.filter = {CUSTOM.x, CUSTOM.y}, .format = RULE, .size = {custom.x, custom.y}}}});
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

bool Settings::IsEnabled() { return enabled; }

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

float Samplers::GetLodBiasOffset(Device) { return lod_bias_offset; }

uint32_t Samplers::GetGeneration(Device) { return sampler_generation; }

ID3D12DescriptorHeap* Database::D3D12::GetBoundHeap(ID3D12GraphicsCommandList*) { return nullptr; }

std::optional<Descriptors::D3D12::Descriptor> Descriptors::D3D12::Read(D3D12_CPU_DESCRIPTOR_HANDLE) { return std::nullopt; }

std::optional<HeapTail::D3D12::RingRange> HeapTail::D3D12::AllocateRing(ID3D12GraphicsCommandList*, ID3D12DescriptorHeap*, uint32_t) { return std::nullopt; }

namespace Allocator {
D3D11::Transient::~Transient()
{
   if (resource)
      resource->Release();
}

D3D11::Transient& D3D11::Transient::operator=(Transient&& other) noexcept
{
   std::swap(resource, other.resource);
   return *this;
}

D3D11::Transient D3D11::AcquireTransient(ID3D11Device* device, const D3D11_TEXTURE2D_DESC& desc)
{
   Transient texture;
   CheckResult(device->CreateTexture2D(&desc, nullptr, &texture.resource), "CreateTexture2D");
   return texture;
}

D3D12::Transient D3D12::AcquireTransient(ID3D12GraphicsCommandList*, const D3D12_RESOURCE_DESC&, D3D12_RESOURCE_STATES) { return {}; }

void D3D12::Transient::SetState(D3D12_RESOURCE_STATES) {}

void D3D12::Transient::Transition(ID3D12GraphicsCommandList*, D3D12_RESOURCE_STATES) {}
} // namespace Allocator
} // namespace Resources

namespace Draw {
// The nearest texel of all of the view, into all of the target
bool D3D11::Copy(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, CopyOptions)
{
   constexpr std::string_view SOURCE = "Texture2D t : register(t0); float4 VS(uint i : SV_VertexID, out float2 uv : UV) : SV_Position { uv = float2(i == 1 ? 2 : 0, i == 2 ? 2 : 0); return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }"
                                       "float4 PS(float4 p : SV_Position, float2 uv : UV) : SV_Target { float2 s; t.GetDimensions(s.x, s.y); return t.Load(int3(uv * s, 0)); }";
   static ComPtr<ID3DBlob> vs, ps;
   if (!vs)
   {
      CheckResult(D3DCompile(SOURCE.data(), SOURCE.size(), nullptr, nullptr, nullptr, "VS", "vs_5_0", 0, 0, &vs, nullptr), "VS");
      CheckResult(D3DCompile(SOURCE.data(), SOURCE.size(), nullptr, nullptr, nullptr, "PS", "ps_5_0", 0, 0, &ps, nullptr), "PS");
   }
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11Device1> device1;
   ComPtr<ID3D11DeviceContext1> context1;
   ComPtr<ID3DDeviceContextState> own, game;
   ComPtr<ID3D11VertexShader> vertex_shader;
   ComPtr<ID3D11PixelShader> pixel_shader;
   ComPtr<ID3D11Resource> resource;
   ComPtr<ID3D11Texture2D> texture;
   context->GetDevice(&device);
   CheckResult(device.As(&device1), "ID3D11Device1");
   CheckResult(context->QueryInterface(IID_PPV_ARGS(&context1)), "ID3D11DeviceContext1");
   const D3D_FEATURE_LEVEL level = device->GetFeatureLevel();
   CheckResult(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &own), "CreateDeviceContextState");
   CheckResult(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex_shader), "CreateVertexShader");
   CheckResult(device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel_shader), "CreatePixelShader");
   target->GetResource(&resource);
   CheckResult(resource.As(&texture), "ID3D11Texture2D");
   D3D11_TEXTURE2D_DESC desc;
   D3D11_RENDER_TARGET_VIEW_DESC view_desc;
   texture->GetDesc(&desc);
   target->GetDesc(&view_desc);
   const UINT mip = view_desc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? view_desc.Texture2DArray.MipSlice : view_desc.Texture2D.MipSlice;
   const D3D11_VIEWPORT viewport = {0.f, 0.f, float(std::max(desc.Width >> mip, 1u)), float(std::max(desc.Height >> mip, 1u)), 0.f, 1.f};
   context1->SwapDeviceContextState(own.Get(), &game);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
   context->VSSetShader(vertex_shader.Get(), nullptr, 0);
   context->PSSetShader(pixel_shader.Get(), nullptr, 0);
   context->PSSetShaderResources(0, 1, &source);
   context->RSSetViewports(1, &viewport);
   context->OMSetRenderTargets(1, &target, nullptr);
   context->Draw(3, 0);
   context1->SwapDeviceContextState(game.Get(), nullptr);
   d3d11_blits++;
   if (on_blit)
      std::exchange(on_blit, {})();
   return true;
}

bool D3D11::Scale(ID3D11DeviceContext* context, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, CopyOptions options) { return Copy(context, source, target, options); }

bool D3D12::Copy(ID3D12GraphicsCommandList*, ID3D12Resource* destination, ID3D12Resource* source, const CopyOptions&)
{
   d3d12_blits.push_back({destination, source});
   return true;
}

bool D3D12::Scale(ID3D12GraphicsCommandList* list, ID3D12Resource* destination, ID3D12Resource* source, const CopyOptions& options) { return Copy(list, destination, source, options); }

void D3D12::RecordViewports(ID3D12GraphicsCommandList*, UINT, const D3D12_VIEWPORT* viewports) { d3d12_area.x = viewports->Width; }

void D3D12::RecordScissorRects(ID3D12GraphicsCommandList*, UINT, const D3D12_RECT* rects) { d3d12_area.y = float(rects->right - rects->left); }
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

   ComPtr<ID3D11Texture2D> CreateTexture(const D3D11_TEXTURE2D_DESC1& desc, bool back_buffer = false)
   {
      const D3D11_TEXTURE2D_DESC desc0 = {desc.Width, desc.Height, desc.MipLevels, desc.ArraySize, desc.Format, desc.SampleDesc, desc.Usage, desc.BindFlags, desc.CPUAccessFlags, desc.MiscFlags};
      ComPtr<ID3D11Texture2D> texture;
      CheckResult(device->CreateTexture2D(&desc0, nullptr, &texture), "CreateTexture2D");
      Mirrors::D3D11::UpgradeTexture(device.Get(), desc, nullptr, texture.Get(), back_buffer);
      return texture;
   }

   static ComPtr<ID3D11Resource> GetResource(const Texture& target)
   {
      ComPtr<ID3D11Resource> resource;
      target->GetResource(&resource);
      return resource;
   }

   // `slices`: with more than one, a texture that is never scaled. The view is of the last mip.
   Texture Create(DXGI_FORMAT format, UINT slices = 1, bool back_buffer = false, uint2 size = RENDER, UINT mips = 1)
   {
      const ComPtr<ID3D11Texture2D> texture = CreateTexture({.Width = size.x, .Height = size.y, .MipLevels = mips, .ArraySize = slices, .Format = format, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE}, back_buffer);
      D3D11_RENDER_TARGET_VIEW_DESC1 view_desc = {.Format = format, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D, .Texture2D = {.MipSlice = mips - 1}}, game_desc;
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
      Mirrors::D3D11::SwapViews(context.Get(), views.data(), UINT(targets.size()));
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

   // Binds only the targets and prepares their draw: the viewport and the scissor stay as they are
   void Bind(uint32_t hash, const std::vector<Texture>& targets)
   {
      std::array<ID3D11RenderTargetView*, 8> views = {};
      for (size_t i = 0; i < targets.size(); i++)
         views[i] = targets[i].Get();
      Mirrors::D3D11::SwapViews(context.Get(), views.data(), UINT(targets.size()));
      context->OMSetRenderTargets(UINT(targets.size()), views.data(), nullptr);
      shader.hash = hash;
      Mirrors::PrepareDrawOrDispatch(context.Get(), false);
   }

   void SetScissor(const D3D11_RECT& rect)
   {
      context->RSSetScissorRects(1, &rect);
      Mirrors::BindScissorRects(context.Get(), 1, &rect);
   }

   // Widths of the viewport and the scissor bound
   Math::float2 GetArea()
   {
      UINT viewports = 1, scissors = 1;
      D3D11_VIEWPORT viewport = {};
      D3D11_RECT scissor = {};
      context->RSGetViewports(&viewports, &viewport);
      context->RSGetScissorRects(&scissors, &scissor);
      return {viewport.Width, float(scissor.right - scissor.left)};
   }

   // UpdateSubresource of a RGBA8 texture, each texel `red` of its position in it
   template <typename Red>
   void Upload(const ComPtr<ID3D11Resource>& resource, const D3D11_BOX& box, Red red, UINT subresource = 0)
   {
      const UINT width = box.right - box.left, height = box.bottom - box.top;
      std::vector<uint32_t> texels(size_t(width) * height);
      for (UINT i = 0; i < texels.size(); i++)
         texels[i] = uint32_t(red(box.left + i % width, box.top + i / width));
      if (!Mirrors::D3D11::WriteSubresource(context.Get(), resource.Get(), subresource, &box, texels.data(), width * 4, 0))
         context->UpdateSubresource(resource.Get(), subresource, &box, texels.data(), width * 4, 0);
   }

   void CopyRegion(const ComPtr<ID3D11Resource>& destination, UINT x, UINT y, const ComPtr<ID3D11Resource>& source, const D3D11_BOX* box = nullptr)
   {
      if (!Mirrors::D3D11::RedirectCopyRegion(context.Get(), destination.Get(), 0, x, y, 0, source.Get(), 0, box, 0))
         context->CopySubresourceRegion(destination.Get(), 0, x, y, 0, source.Get(), 0, box);
   }

   // Red (0 to 255) of what Luma has the texture's texel in
   int Read(const ComPtr<ID3D11Resource>& game_resource, UINT x, UINT y, UINT subresource = 0)
   {
      ID3D11Resource* resource = Mirrors::GetEffectiveResource(game_resource.Get());
      ComPtr<ID3D11Texture2D> texture, copy;
      CheckResult(resource->QueryInterface(IID_PPV_ARGS(&texture)), "ID3D11Texture2D");
      D3D11_TEXTURE2D_DESC desc;
      texture->GetDesc(&desc);
      const D3D11_BOX box = {x, y, 0, x + 1, y + 1, 1};
      desc = {1, 1, 1, 1, desc.Format, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
      CheckResult(device->CreateTexture2D(&desc, nullptr, &copy), "CreateTexture2D");
      context->CopySubresourceRegion(copy.Get(), 0, 0, 0, 0, resource, subresource, &box);
      D3D11_MAPPED_SUBRESOURCE mapped;
      CheckResult(context->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map");
      const uint16_t half = *static_cast<const uint16_t*>(mapped.pData);
      context->Unmap(copy.Get(), 0);
      if (desc.Format != UPGRADED)
         return half & 0xFF;
      return half ? int(std::lround(std::ldexp(1.0 + (half & 0x3FF) / 1024.0, (half >> 10) - 15) * 255.0)) : 0;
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

   // As a draw of a deferred context asks for one, until the present
   void Queue(const Texture& target)
   {
      const ComPtr<ID3D11Resource> resource = GetResource(target);
      const Resources::Upgrade::TextureInfo info = *Mirrors::D3D11::Internal::DescribeResource(resource.Get());
      Resources::Upgrade::TextureInfo scaled = info;
      scaled.width = output.x;
      scaled.height = output.y;
      Mirrors::D3D11::Internal::QueueDeferredChainMirror(device.Get(), resource.Get(), info, scaled, {Resources::Chains::OriginKind::Seed, SEED});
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

   // The view is of the last mip
   Texture Create(DXGI_FORMAT format, UINT16 slices = 1, bool back_buffer = false, uint2 size = RENDER, UINT16 mips = 1)
   {
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = size.x, .Height = size.y, .DepthOrArraySize = slices, .MipLevels = mips, .Format = format, .SampleDesc = {1, 0}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      Texture texture = {.view = heap->GetCPUDescriptorHandleForHeapStart()};
      CheckResult(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texture.resource)), "CreateCommittedResource");
      Mirrors::D3D12::UpgradeResource(device.Get(), texture.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, false, back_buffer);
      texture.view.ptr += SIZE_T(views++) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      D3D12_RENDER_TARGET_VIEW_DESC view_desc = {.Format = format, .ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D, .Texture2D = {.MipSlice = mips - 1u}};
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

   // Binds only the targets and prepares their draw: the viewport and the scissor stay as they are
   void Bind(uint32_t hash, const std::vector<Texture>& targets)
   {
      std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> handles;
      for (const Texture& target : targets)
         handles.push_back(target.view);
      const D3D12_CPU_DESCRIPTOR_HANDLE* bound = handles.data();
      const D3D12_CPU_DESCRIPTOR_HANDLE* depth = nullptr;
      BOOL single_range = FALSE;
      Mirrors::D3D12::BindRenderTargets(list.Get(), UINT(handles.size()), bound, single_range, depth, true);
      shader.hash = hash;
      Mirrors::PrepareDrawOrDispatch(list.Get(), false);
   }

   void SetScissor(const D3D12_RECT& rect)
   {
      const D3D12_RECT* rects = &rect;
      UINT count = 1;
      Mirrors::BindScissorRects(list.Get(), count, rects);
      Luma::Draw::D3D12::RecordScissorRects(list.Get(), count, rects);
   }

   static Math::float2 GetArea() { return d3d12_area; }

   // The texture with a copy of its view, in another descriptor
   Texture CopyView(const Texture& texture)
   {
      Texture copy = {texture.resource, heap->GetCPUDescriptorHandleForHeapStart()};
      copy.view.ptr += SIZE_T(views++) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      CopyView(copy.view, texture.view);
      return copy;
   }

   void CopyView(D3D12_CPU_DESCRIPTOR_HANDLE destination, D3D12_CPU_DESCRIPTOR_HANDLE source)
   {
      Mirrors::D3D12::TrackCopiedDescriptors(device.Get(), destination, source, 1, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, true, true);
   }

   void Queue(const Texture& target) { Draw(SEED, {target}); }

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
   if constexpr (std::is_same_v<Game, D3D11Game>)
   {
      // Its mirror got the game's size with that, the other's does now
      CHECK(game.Draw(OTHER, {scene, velocity}) == (std::vector<Target>{{RENDER, UPGRADED}, {RENDER, NARROW}}));
      Scaling::Begin(game.device.Get());
      CHECK(game.DrawScaled({scene, velocity}) == (std::vector<Target>{{OUTPUT, UPGRADED}, {OUTPUT, NARROW}}));
   }
   else
      CHECK(game.Draw(OTHER, {scene, velocity}) == (std::vector<Target>{{OUTPUT, UPGRADED}, {OUTPUT, NARROW}}));
}

template <typename Game>
void TestIntegerTargets()
{
   // Indices can't be scaled: none of the draw's targets is
   Game game;
   const auto scene = game.Create(PLAIN), indices = game.Create(DXGI_FORMAT_R8G8B8A8_UINT);
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene, indices}) == (std::vector<Target>{{RENDER, UPGRADED}, {RENDER, DXGI_FORMAT_R8G8B8A8_UINT}}));
   CHECK(game.GetMirror(indices) == Target{});
   // One that has the upgraded format already needs no mirror then
   const auto upgraded = game.Create(UPGRADED);
   game.DrawScaled({upgraded, indices});
   CHECK(game.GetMirror(upgraded) == Target{});
}

template <typename Game>
void TestUpgradedSeeds()
{
   // A seed's target that has the upgrade's format in the game already
   Game game;
   const auto scene = game.Create(UPGRADED);
   CHECK(game.DrawScaled({scene}) == (std::vector<Target>{{RENDER, UPGRADED}}) && game.GetMirror(scene) == Target{});
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene}) == (std::vector<Target>{{OUTPUT, UPGRADED}}));
}

void TestD3D11UpgradedDispatchSeeds()
{
   D3D11Game game;
   const auto texture = game.CreateTexture({.Width = RENDER.x, .Height = RENDER.y, .MipLevels = 1, .ArraySize = 1, .Format = UPGRADED, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_UNORDERED_ACCESS});
   ComPtr<ID3D11UnorderedAccessView> view, bound;
   D3D11_UNORDERED_ACCESS_VIEW_DESC1 game_desc;
   CheckResult(game.device->CreateUnorderedAccessView(texture.Get(), nullptr, &view), "CreateUnorderedAccessView");
   Mirrors::D3D11::UpgradeView(game.device.Get(), texture.Get(), static_cast<const D3D11_UNORDERED_ACCESS_VIEW_DESC1*>(nullptr), view.Get(), game_desc);
   shader.hash = SEED;
   bound_shaders.shaders[size_t(ShaderStage::Compute)] = &shader;
   for (const bool scaling : {false, true})
   {
      if (scaling)
         Scaling::Begin(game.device.Get());
      game.context->CSSetUnorderedAccessViews(0, 1, view.GetAddressOf(), nullptr);
      Mirrors::PrepareDrawOrDispatch(game.context.Get(), true);
      const std::optional<Mirrors::MirrorSummary> mirror = Mirrors::FindMirrorSummary(texture.Get());
      CHECK(mirror.has_value() == scaling && (!mirror || uint2{mirror->mirror_info.width, mirror->mirror_info.height} == OUTPUT));
      game.context->CSGetUnorderedAccessViews(0, 1, bound.ReleaseAndGetAddressOf());
      CHECK(bound && (bound != view) == scaling);
   }
   bound_shaders.shaders[size_t(ShaderStage::Compute)] = nullptr;
}

void TestD3D11PixelShaderWrites()
{
   // A target replaced at its draw leaves the pixel shader's UAVs bound
   D3D11Game game;
   const auto scene = game.Create(PLAIN);
   constexpr D3D11_BUFFER_DESC DESC = {.ByteWidth = 16, .BindFlags = D3D11_BIND_UNORDERED_ACCESS, .MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS};
   constexpr D3D11_UNORDERED_ACCESS_VIEW_DESC VIEW = {.Format = DXGI_FORMAT_R32_TYPELESS, .ViewDimension = D3D11_UAV_DIMENSION_BUFFER, .Buffer = {.NumElements = 4, .Flags = D3D11_BUFFER_UAV_FLAG_RAW}};
   ComPtr<ID3D11Buffer> buffer;
   ComPtr<ID3D11UnorderedAccessView> view, bound;
   CheckResult(game.device->CreateBuffer(&DESC, nullptr, &buffer), "CreateBuffer");
   CheckResult(game.device->CreateUnorderedAccessView(buffer.Get(), &VIEW, &view), "CreateUnorderedAccessView");
   Scaling::Begin(game.device.Get());
   game.context->OMSetRenderTargetsAndUnorderedAccessViews(1, scene.GetAddressOf(), nullptr, 1, 1, view.GetAddressOf(), nullptr);
   shader.hash = SEED;
   Mirrors::PrepareDrawOrDispatch(game.context.Get(), false);
   ComPtr<ID3D11RenderTargetView> target;
   game.context->OMGetRenderTargetsAndUnorderedAccessViews(1, &target, nullptr, 1, 1, &bound);
   CHECK(target && game.Describe(target.Get()).size == OUTPUT && bound == view);
}

void TestD3D11ChainSources()
{
   // Drawn from two textures: one scaled, and one that isn't, whose format goes on
   D3D11Game game;
   const auto scene = game.Create(PLAIN), velocity = game.Create(NARROW), rule = game.Create(RULE), target = game.Create(PLAIN);
   std::array<ComPtr<ID3D11ShaderResourceView>, 2> views;
   for (size_t i = 0; i < views.size(); i++)
   {
      const ComPtr<ID3D11Resource> texture = game.GetResource(i == 0 ? velocity : rule);
      D3D11_SHADER_RESOURCE_VIEW_DESC1 game_desc;
      CheckResult(game.device->CreateShaderResourceView(texture.Get(), nullptr, &views[i]), "CreateShaderResourceView");
      Mirrors::D3D11::UpgradeView(game.device.Get(), texture.Get(), static_cast<const D3D11_SHADER_RESOURCE_VIEW_DESC1*>(nullptr), views[i].Get(), game_desc);
   }
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene, velocity});
   CHECK(game.GetMirror(velocity) == (Target{OUTPUT, NARROW}) && game.GetMirror(rule) == (Target{RENDER, UPGRADED}));
   game.context->OMSetRenderTargets(0, nullptr, nullptr);
   std::array<ID3D11ShaderResourceView*, 2> bound = {views[0].Get(), views[1].Get()};
   Mirrors::D3D11::SwapViews(game.context.Get(), ShaderStage::Pixel, 0, bound.data(), UINT(bound.size()));
   game.context->PSSetShaderResources(0, UINT(bound.size()), bound.data());
   CHECK(game.Draw(OTHER, {target}) == (std::vector<Target>{{OUTPUT, UPGRADED}}));
}

template <typename Game>
void TestKeptViewports()
{
   // The game goes on to other targets with the viewport and the scissor it has
   Game game;
   const auto scene = game.Create(RULE), layers = game.Create(NARROW, 2);
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene});
   game.SetScissor({0, 0, LONG(RENDER.x), LONG(RENDER.y)});
   for (int i = 0; i < 2; i++)
   {
      game.Bind(OTHER, {layers});
      CHECK(game.GetArea() == (Math::float2{float(RENDER.x), float(RENDER.x)}));
      game.Bind(OTHER, {scene});
      CHECK(game.GetArea() == (Math::float2{float(OUTPUT.x), float(OUTPUT.x)}));
   }
   // To one of another scale too
   SetRules({CUSTOM.x * 3, CUSTOM.y * 3});
   const auto custom = game.Create(RULE, 1, false, CUSTOM);
   game.Bind(OTHER, {custom});
   CHECK(game.GetArea() == (Math::float2{float(RENDER.x * 3), float(RENDER.x * 3)}));
   SetRules({48, 48});
}

// Draws beside a target that can't be scaled are in what is read after them, over what the scaled mirror had
void TestD3D11MixedTargets()
{
   D3D11Game game;
   const auto scene = game.Create(PLAIN), rule = game.Create(RULE), layers = game.Create(NARROW, 2);
   const auto rule_texture = game.GetResource(rule);
   constexpr int DRAWS = 4;
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene});
   d3d11_blits = 0;
   for (int i = 0; i < DRAWS; i++)
      CHECK(game.Draw(OTHER, {scene, layers}) == (std::vector<Target>{{RENDER, UPGRADED}, {RENDER, NARROW}}));
   std::printf("a scaled target beside one that isn't: %zu copies in %d draws\n", d3d11_blits, DRAWS);
   CHECK(d3d11_blits == 1 && game.GetMirror(scene) == (Target{RENDER, UPGRADED}));

   // The image, then the draw
   game.DrawScaled({rule});
   const auto texel = [](UINT x, UINT y) { return x * 2 + y; };
   game.Upload(rule_texture, {0, 0, 0, RENDER.x, RENDER.y, 1}, texel);
   game.Bind(OTHER, {rule, layers});
   CHECK(game.GetMirror(rule) == (Target{RENDER, UPGRADED}) && game.Read(rule_texture, 8, 4) == int(texel(8, 4)) && game.Read(rule_texture, 63, 31) == int(texel(63, 31)));
   game.context->Draw(3, 0);
   CHECK(game.Read(rule_texture, 8, 4) == 255);

   // Alone, one that got its mirror after the bind keeps it
   game.DrawScaled({scene});
   game.context->OMSetRenderTargets(1, scene.GetAddressOf(), nullptr);
   shader.hash = OTHER;
   Mirrors::PrepareDrawOrDispatch(game.context.Get(), false);
   CHECK(game.GetMirror(scene).size == OUTPUT);
}

// A texture that was drawn to beside a target that can't be scaled has the game's size from the next present on
void TestD3D12KeptSizes()
{
   D3D12Game game;
   auto scene = game.Create(PLAIN);
   const auto velocity = game.Create(NARROW), rule = game.Create(RULE), layers = game.Create(NARROW, 2);
   const std::vector<Target> kept = {{RENDER, UPGRADED}, {RENDER, NARROW}};
   const auto clash = [&](const D3D12Game::Texture& texture) {
      Scaling::Begin(game.device.Get());
      CHECK(game.DrawScaled({texture}) == (std::vector<Target>{{OUTPUT, UPGRADED}}));
      CHECK(game.Draw(OTHER, {texture, layers})[0].size == RENDER && game.GetMirror(texture).size == OUTPUT);
      game.Present();
      CHECK(game.GetMirror(texture) == (Target{RENDER, UPGRADED}));
   };
   clash(scene);

   // Whatever asks for a scaled one, and nothing is copied for it
   d3d12_blits.clear();
   for (int i = 0; i < 3; i++)
   {
      Scaling::Begin(game.device.Get());
      CHECK(game.DrawScaled({scene}) == (std::vector<Target>{{RENDER, UPGRADED}}));
      CHECK(game.Draw(OTHER, {scene, layers}) == kept && game.DrawScaled({scene, velocity}) == kept);
      Mirrors::InvalidateScaledMirrors(game.device.Get(), false);
      CHECK(game.GetMirror(scene) == (Target{RENDER, UPGRADED}));
   }
   CHECK(d3d12_blits.empty() && Scaling::GetStats(game.device.Get()).scaled_mirrors == 0);

   // A clear between two draws is of what they have bound
   const std::array views = {scene.view, layers.view};
   for (int i = 0; i < 2; i++)
   {
      const D3D12_CPU_DESCRIPTOR_HANDLE *bound = views.data(), *depth = nullptr;
      const D3D12_RECT* rects = nullptr;
      D3D12_CPU_DESCRIPTOR_HANDLE cleared = scene.view;
      BOOL single_range = FALSE;
      Mirrors::D3D12::BindRenderTargets(game.list.Get(), UINT(views.size()), bound, single_range, depth, true);
      Mirrors::PrepareDrawOrDispatch(game.list.Get(), false);
      Mirrors::D3D12::PrepareClear(cleared, 0, rects, true);
      CHECK(cleared.ptr == bound[0].ptr && Mirrors::D3D12::GetDescriptorResource(cleared) == Mirrors::FindMirror(scene.resource.Get()));
   }

   // A frame that isn't scaled doesn't change it, the setting and the resolutions do
   game.Present();
   game.Present();
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene})[0].size == RENDER);
   for (const bool is_enabled : {false, true})
   {
      enabled = is_enabled;
      game.Present();
   }
   clash(scene);
   for (const uint2 size : {uint2{RENDER.x / 2, RENDER.y / 2}, RENDER})
   {
      render = size;
      game.Present();
   }
   clash(scene);
   clash(rule);

   // Two that are scaled, the second one later, until one of them isn't
   Scaling::Begin(game.device.Get());
   const auto other = game.Create(PLAIN);
   CHECK(game.DrawScaled({other})[0].size == OUTPUT);
   Mirrors::D3D12::Internal::TryQueueDirectChain(game.list.Get(), scene.resource.Get(), other.resource.Get());
   CHECK(game.DrawScaled({other, velocity}) == (std::vector<Target>{{OUTPUT, UPGRADED}, {OUTPUT, NARROW}}));
   CHECK(game.GetMirror(scene).size == RENDER);
   game.Draw(OTHER, {other, layers});
   CHECK(game.Draw(OTHER, {other, velocity})[1].size == OUTPUT);
   game.Present();
   CHECK(game.Draw(OTHER, {other, velocity}) == kept);
   Scaling::Begin(game.device.Get());
   game.Draw(OTHER, {other, velocity});
   game.Present();
   CHECK(game.GetMirror(velocity) == (Target{RENDER, NARROW}));

   // The kept size goes with the texture
   const uint32_t mirrors = Mirrors::GetStats().mirrors;
   CHECK(scene.resource.Reset() == 0 && Mirrors::GetStats().mirrors == mirrors - 1);
   scene = game.Create(PLAIN);
   clash(scene);

   // One of a rule's own size gets it back
   constexpr uint2 LARGE = {48, 48};
   const auto custom = game.Create(RULE, 1, false, CUSTOM), custom_layers = game.Create(NARROW, 2, false, CUSTOM);
   CHECK(game.GetMirror(custom) == (Target{LARGE, RULE}));
   game.Bind(OTHER, {custom, custom_layers});
   game.Present();
   CHECK(game.GetMirror(custom) == (Target{CUSTOM, RULE}));
   enabled = false;
   game.Present();
   CHECK(game.GetMirror(custom) == (Target{LARGE, RULE}));
   enabled = true;
}

// The depth buffer has the size of the targets bound with it
void TestD3D11Depth(DXGI_FORMAT format, DXGI_FORMAT view_format, const std::vector<DXGI_FORMAT>& read_formats)
{
   D3D11Game game;
   const auto scene = game.Create(PLAIN), layers = game.Create(NARROW, 2);
   const auto texture = game.CreateTexture({.Width = RENDER.x, .Height = RENDER.y, .MipLevels = 1, .ArraySize = 1, .Format = format, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE});
   ComPtr<ID3D11DepthStencilView> depth;
   const D3D11_DEPTH_STENCIL_VIEW_DESC view = {.Format = view_format, .ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D};
   D3D11_DEPTH_STENCIL_VIEW_DESC game_desc;
   CheckResult(game.device->CreateDepthStencilView(texture.Get(), &view, &depth), "CreateDepthStencilView");
   Mirrors::D3D11::UpgradeView(game.device.Get(), texture.Get(), &view, depth.Get(), game_desc);
   // Its depth and its stencil, if it has one, as shaders read them
   std::vector<ComPtr<ID3D11ShaderResourceView>> read(read_formats.size());
   for (size_t i = 0; i < read.size(); i++)
   {
      const D3D11_SHADER_RESOURCE_VIEW_DESC1 read_desc = {.Format = read_formats[i], .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = {.MipLevels = 1}};
      D3D11_SHADER_RESOURCE_VIEW_DESC1 game_read_desc;
      ComPtr<ID3D11Device3> device3;
      ComPtr<ID3D11ShaderResourceView1> read_view;
      CheckResult(game.device.As(&device3), "ID3D11Device3");
      CheckResult(device3->CreateShaderResourceView1(texture.Get(), &read_desc, &read_view), "CreateShaderResourceView1");
      Mirrors::D3D11::UpgradeView(game.device.Get(), texture.Get(), &read_desc, read_view.Get(), game_read_desc);
      read[i] = read_view;
   }
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene});
   const Resources::Upgrade::TextureInfo info = *Mirrors::D3D11::Internal::DescribeResource(texture.Get());
   Resources::Upgrade::TextureInfo scaled = info;
   scaled.width = OUTPUT.x;
   scaled.height = OUTPUT.y;
   CHECK(Mirrors::D3D11::Internal::MaterializeChainMirror(game.device.Get(), texture.Get(), info, scaled, {Resources::Chains::OriginKind::IndirectChain, OTHER}));
   const auto is_scaled = [&](std::vector<ID3D11RenderTargetView*> targets) {
      ID3D11DepthStencilView* bound = depth.Get();
      Mirrors::D3D11::SwapViews(game.context.Get(), targets.data(), UINT(targets.size()));
      Mirrors::D3D11::SwapView(game.context.Get(), bound, targets);
      return bound != depth.Get();
   };
   CHECK(is_scaled({scene.Get()}) && is_scaled({nullptr, scene.Get()}) && is_scaled({}));
   CHECK(!is_scaled({scene.Get(), layers.Get()}) && !is_scaled({layers.Get()}));
   // The size of the targets is that of the mip that is bound
   const auto mips = game.Create(PLAIN, 1, false, OUTPUT, 2);
   CHECK(!is_scaled({mips.Get()}));
   ComPtr<ID3D11Resource> mipped;
   mips->GetResource(&mipped);
   const Resources::Upgrade::TextureInfo mips_info = *Mirrors::D3D11::Internal::DescribeResource(mipped.Get());
   Resources::Upgrade::TextureInfo mips_scaled = mips_info;
   mips_scaled.width = OUTPUT.x * 2;
   mips_scaled.height = OUTPUT.y * 2;
   CHECK(Mirrors::D3D11::Internal::MaterializeChainMirror(game.device.Get(), mipped.Get(), mips_info, mips_scaled, {Resources::Chains::OriginKind::IndirectChain, OTHER}));
   CHECK(is_scaled({mips.Get()}));
   for (size_t i = 0; i < read.size(); i++)
   {
      ID3D11ShaderResourceView* bound = read[i].Get();
      D3D11_SHADER_RESOURCE_VIEW_DESC desc;
      Mirrors::D3D11::SwapViews(game.context.Get(), ShaderStage::Pixel, 0, &bound, 1);
      bound->GetDesc(&desc);
      CHECK(bound != read[i].Get() && desc.Format == read_formats[i]);
   }
}

void TestD3D12Depth()
{
   D3D12Game game;
   const auto scene = game.Create(PLAIN), layers = game.Create(NARROW, 2);
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   constexpr D3D12_DESCRIPTOR_HEAP_DESC HEAP_DESC = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV, .NumDescriptors = 1};
   const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = RENDER.x, .Height = RENDER.y, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT_D32_FLOAT, .SampleDesc = {1, 0}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL};
   ComPtr<ID3D12DescriptorHeap> heap;
   ComPtr<ID3D12Resource> texture;
   CheckResult(game.device->CreateDescriptorHeap(&HEAP_DESC, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
   Mirrors::D3D12::TrackHeap(game.device.Get(), heap.Get(), HEAP_DESC);
   CheckResult(game.device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, IID_PPV_ARGS(&texture)), "CreateCommittedResource");
   Mirrors::D3D12::UpgradeResource(game.device.Get(), texture.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, nullptr, false, false);
   const D3D12_CPU_DESCRIPTOR_HANDLE view = heap->GetCPUDescriptorHandleForHeapStart();
   game.device->CreateDepthStencilView(texture.Get(), nullptr, view);
   Mirrors::D3D12::TrackView(game.device.Get(), view, Mirrors::D3D12::ViewKind::DepthStencil, texture.Get(), nullptr, true);
   const Resources::Upgrade::TextureInfo info = Mirrors::D3D12::Internal::Describe(desc, true);
   Resources::Upgrade::TextureInfo scaled = info;
   scaled.width = OUTPUT.x;
   scaled.height = OUTPUT.y;
   Mirrors::D3D12::Internal::QueueChainMirror(game.device.Get(), texture.Get(), info, scaled, {Resources::Chains::OriginKind::DirectChain});
   const auto mips = game.Create(PLAIN, 1, false, OUTPUT, 2), scaled_mips = game.Create(PLAIN, 1, false, OUTPUT, 2);
   const Resources::Upgrade::TextureInfo mips_info = Mirrors::D3D12::Internal::Describe(scaled_mips.resource->GetDesc(), true);
   Resources::Upgrade::TextureInfo mips_scaled = mips_info;
   mips_scaled.width = OUTPUT.x * 2;
   mips_scaled.height = OUTPUT.y * 2;
   Mirrors::D3D12::Internal::QueueChainMirror(game.device.Get(), scaled_mips.resource.Get(), mips_info, mips_scaled, {Resources::Chains::OriginKind::DirectChain});
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene});
   const auto is_scaled = [&](const std::vector<D3D12_CPU_DESCRIPTOR_HANDLE>& targets) {
      const D3D12_CPU_DESCRIPTOR_HANDLE *bound = targets.data(), *depth = &view;
      BOOL single_range = FALSE;
      Mirrors::D3D12::BindRenderTargets(game.list.Get(), UINT(targets.size()), bound, single_range, depth, true);
      return depth->ptr != view.ptr;
   };
   // The size of the targets is that of the mip that is bound
   CHECK(is_scaled({scaled_mips.view}));
   CHECK(!is_scaled({mips.view}));
   CHECK(is_scaled({scene.view}) && !is_scaled({layers.view}) && !is_scaled({scene.view, layers.view}));

   // It keeps the size with them
   Mirrors::PrepareDrawOrDispatch(game.list.Get(), false);
   game.Present();
   const std::optional<Mirrors::MirrorSummary> mirror = Mirrors::FindMirrorSummary(texture.Get());
   CHECK(game.GetMirror(scene).size == RENDER && mirror && mirror->mirror_info.width == RENDER.x);
}

// What the game writes to a texture lands in the same place of its scaled mirror
void TestD3D11Copies()
{
   D3D11Game game;
   const auto scene = game.Create(RULE), other = game.Create(RULE), layers = game.Create(RULE, 2);
   const auto scene_texture = game.GetResource(scene), other_texture = game.GetResource(other), layers_texture = game.GetResource(layers);
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene})[0].size == OUTPUT && game.DrawScaled({other})[0].size == OUTPUT);
   CHECK(game.GetMirror(layers) == Target{});

   // CPU data: all of it, then a part
   const auto texel = [](UINT x, UINT y) { return x * 2 + y; };
   game.Upload(scene_texture, {0, 0, 0, RENDER.x, RENDER.y, 1}, texel);
   CHECK(game.Read(scene_texture, 0, 0) == 0 && game.Read(scene_texture, 81, 21) == int(texel(40, 10)) && game.Read(scene_texture, 127, 63) == int(texel(63, 31)));
   game.Upload(scene_texture, {32, 16, 0, 64, 32, 1}, [](UINT, UINT) { return 255; });
   CHECK(game.Read(scene_texture, 64, 32) == 255 && game.Read(scene_texture, 127, 63) == 255 && game.Read(scene_texture, 63, 31) == int(texel(31, 15)));

   // Regions, between two scales and in one
   const D3D11_BOX box = {8, 4, 0, 24, 12, 1};
   game.CopyRegion(layers_texture, 32, 16, scene_texture, &box);
   CHECK(game.Read(layers_texture, 32, 16) == int(texel(8, 4)) && game.Read(layers_texture, 47, 23) == int(texel(23, 11)));
   game.CopyRegion(other_texture, 0, 0, layers_texture);
   CHECK(game.Read(other_texture, 64, 32) == int(texel(8, 4)) && game.Read(other_texture, 95, 47) == int(texel(23, 11)));
   game.CopyRegion(other_texture, 0, 16, scene_texture, &box);
   CHECK(game.Read(other_texture, 0, 32) == int(texel(8, 4)) && game.Read(other_texture, 31, 47) == int(texel(23, 11)));

   // A texture that isn't scaled, as large as the mirror
   const auto large = game.CreateTexture({.Width = OUTPUT.x, .Height = OUTPUT.y, .MipLevels = 1, .ArraySize = 2, .Format = RULE, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_SHADER_RESOURCE});
   game.Upload(large, {0, 0, 0, OUTPUT.x, OUTPUT.y, 1}, texel);
   const D3D11_BOX corner = {0, 0, 0, RENDER.x, RENDER.y, 1};
   game.CopyRegion(scene_texture, 0, 0, large, &corner);
   CHECK(game.Read(scene_texture, 127, 63) == int(texel(63, 31)));

   // A resolve of samples that aren't scaled
   const auto samples = game.CreateTexture({.Width = RENDER.x, .Height = RENDER.y, .MipLevels = 1, .ArraySize = 1, .Format = RULE, .SampleDesc = {4, 0}, .BindFlags = D3D11_BIND_RENDER_TARGET});
   ComPtr<ID3D11RenderTargetView> samples_view;
   ID3D11Resource* effective = Mirrors::GetEffectiveResource(samples.Get());
   CheckResult(game.device->CreateRenderTargetView(effective, nullptr, &samples_view), "CreateRenderTargetView");
   constexpr FLOAT WHITE[4] = {1.f, 1.f, 1.f, 1.f};
   game.context->ClearRenderTargetView(samples_view.Get(), WHITE);
   // Through Luma's blit: Direct3D resolves only between equal sizes, though WARP does others too
   bool converted = false;
   on_blit = [&] { converted = true; };
   CHECK(effective != samples.Get() && Mirrors::D3D11::RedirectResolve(game.context.Get(), scene_texture.Get(), 0, samples.Get(), 0, RULE) && converted);
   on_blit = {};
   CHECK(game.Read(scene_texture, 0, 0) == 255 && game.Read(scene_texture, 127, 63) == 255);

   // Each mip of a copy that is converted
   const auto mips = game.CreateTexture({.Width = RENDER.x, .Height = RENDER.y, .MipLevels = 2, .ArraySize = 1, .Format = RULE, .SampleDesc = {1, 0}, .BindFlags = D3D11_BIND_RENDER_TARGET});
   const auto plain = game.CreateTexture({.Width = RENDER.x, .Height = RENDER.y, .MipLevels = 2, .ArraySize = 1, .Format = RULE, .SampleDesc = {1, 0}, .Usage = D3D11_USAGE_STAGING, .CPUAccessFlags = D3D11_CPU_ACCESS_READ});
   CHECK(Mirrors::FindMirror(mips.Get()) && !Mirrors::FindMirror(plain.Get()));
   game.Upload(mips, {0, 0, 0, RENDER.x / 2, RENDER.y / 2, 1}, texel, 1);
   CHECK(Mirrors::D3D11::RedirectCopy(game.context.Get(), plain.Get(), mips.Get()));
   CHECK(game.Read(plain, 20, 10, 1) == int(texel(20, 10)));
}

void TestD3D12Copies()
{
   D3D12Game game;
   const auto scene = game.Create(RULE), other = game.Create(RULE), layers = game.Create(RULE, 2);
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene})[0].size == OUTPUT && game.DrawScaled({other})[0].size == OUTPUT);
   ID3D12Resource* const scene_mirror = Mirrors::FindMirror(scene.resource.Get());
   const auto large = game.Create(PLAIN, 2, false, OUTPUT);

   struct Copied
   {
      bool converted = false;
      ID3D12Resource* destination = nullptr;
      ID3D12Resource* source = nullptr;
      Mirrors::D3D12::CopyRegion region;
   };

   const auto copy = [&](ID3D12Resource* destination, ID3D12Resource* source, const Mirrors::D3D12::CopyRegion& region) {
      d3d12_blits.clear();
      Copied copied = {.destination = destination, .source = source, .region = region};
      copied.converted = Mirrors::D3D12::Copy(game.list.Get(), copied.destination, copied.source, copied.region, true);
      return copied;
   };

   // Two scaled ones: the region in both
   const D3D12_BOX part = {8, 4, 0, 24, 12, 1}, whole = {0, 0, 0, RENDER.x, RENDER.y, 1};
   Copied copied = copy(other.resource.Get(), scene.resource.Get(), {.convertible = true, .offset = {32, 16, 0}, .box = &part});
   CHECK(!copied.converted && copied.source == scene_mirror && copied.region.offset == (std::array<UINT, 3>{64, 32, 0}));
   CHECK(copied.region.box->left == 16 && copied.region.box->top == 8 && copied.region.box->right == 48 && copied.region.box->bottom == 24);

   // From a scaled one to one that isn't: all of it is scaled, also when the game names all of it
   for (const D3D12_BOX* box : {static_cast<const D3D12_BOX*>(nullptr), &whole})
   {
      copied = copy(layers.resource.Get(), scene.resource.Get(), {.convertible = true, .box = box});
      CHECK(copied.converted && d3d12_blits == (std::vector<std::array<ID3D12Resource*, 2>>{{layers.resource.Get(), scene_mirror}}));
   }

   // A part can't be: the game's textures, with the game's region
   copied = copy(layers.resource.Get(), scene.resource.Get(), {.convertible = true, .offset = {32, 16, 0}, .box = &part});
   CHECK(!copied.converted && d3d12_blits.empty() && copied.source == scene.resource.Get() && copied.region.box == &part && copied.region.offset[0] == 32);

   // A texture that isn't scaled, as large as the mirror: the game's copy is a quarter of it
   copied = copy(large.resource.Get(), scene.resource.Get(), {.convertible = true});
   CHECK(!copied.converted && d3d12_blits.empty() && copied.destination == large.resource.Get() && copied.source == scene.resource.Get());
}

void TestD3D12CopiedViews()
{
   D3D12Game game;
   const auto scene = game.Create(RULE), other = game.Create(RULE), plain = game.Create(PLAIN);
   const auto copy = game.CopyView(scene), overwritten = game.CopyView(scene), plain_copy = game.CopyView(plain);
   game.CopyView(overwritten.view, other.view);

   // A copy follows its texture to each mirror it gets
   Scaling::Begin(game.device.Get());
   CHECK(game.DrawScaled({scene})[0].size == OUTPUT && game.DrawScaled({plain})[0].size == OUTPUT);
   const auto is_bound_to = [](const D3D12Game::Texture& view, const D3D12Game::Texture& texture) {
      const D3D12_CPU_DESCRIPTOR_HANDLE mirror = Mirrors::D3D12::FindMirrorHandle(view.view), wanted = Mirrors::D3D12::FindMirrorHandle(texture.view);
      return mirror.ptr && wanted.ptr && Mirrors::D3D12::GetDescriptorResource(view.view) == texture.resource.Get();
   };
   CHECK(is_bound_to(copy, scene) && is_bound_to(plain_copy, plain) && is_bound_to(overwritten, other));
   CHECK(game.Draw(OTHER, {copy})[0].size == OUTPUT && game.Draw(OTHER, {plain_copy})[0].size == OUTPUT);
   Mirrors::InvalidateScaledMirrors(game.device.Get());
   CHECK(is_bound_to(copy, scene) && is_bound_to(overwritten, other) && !Mirrors::D3D12::FindMirrorHandle(plain_copy.view).ptr);
}

void TestRects()
{
   // Off, as some games set it
   const Scaling::Rect off = Scaling::RescaleRect({INT32_MIN, INT32_MIN, INT32_MAX, INT32_MAX}, {2.f, 1.5f});
   CHECK(off.left == INT32_MIN && off.top == INT32_MIN && off.right == INT32_MAX && off.bottom == INT32_MAX);
   const Scaling::Rect part = Scaling::RescaleRect({-3, 5, 64, 32}, {2.f, 1.5f});
   CHECK(part.left == -6 && part.top == 8 && part.right == 128 && part.bottom == 48);
}

template <typename Game>
void TestCustomDimensions()
{
   // What the rules size doesn't come and go with the scaling
   Game game;
   const auto texture = game.Create(RULE, 1, false, CUSTOM);
   CHECK(game.GetMirror(texture) == (Target{{48, 48}, RULE}));
   for (const bool restore_rules : {false, true})
   {
      Scaling::Begin(game.device.Get());
      Mirrors::InvalidateScaledMirrors(game.device.Get(), restore_rules);
      CHECK(game.GetMirror(texture) == (Target{{48, 48}, RULE}));
   }
   SetRules({36, 36});
   Mirrors::InvalidateScaledMirrors(game.device.Get());
   CHECK(game.GetMirror(texture) == (Target{{36, 36}, RULE}));
   SetRules({48, 48});
}

// A mirror that comes or goes in the middle of a texture's life takes its image along
void TestD3D11Contents()
{
   D3D11Game game;
   const auto texel = [](UINT x, UINT y) { return x * 2 + y; };
   const D3D11_BOX all = {0, 0, 0, RENDER.x, RENDER.y, 1};
   const auto upload = [&](const D3D11Game::Texture& target) { game.Upload(game.GetResource(target), all, texel); };
   const auto keeps = [&](const D3D11Game::Texture& target) {
      const UINT scale = Mirrors::FindMirrorSummary(game.GetResource(target).Get())->mirror_info.width / RENDER.x;
      return game.Read(game.GetResource(target), 63 * scale, 31 * scale) == int(texel(63, 31)) && game.Read(game.GetResource(target), 8 * scale, 4 * scale) == int(texel(8, 4));
   };

   // Dropped, then made again at a bind, from what the game's texture got in between
   const auto scene = game.Create(RULE), other = game.Create(RULE);
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene});
   game.DrawScaled({other});
   Scaling::End(game.device.Get());
   Mirrors::InvalidateScaledMirrors(game.device.Get(), false);
   upload(scene);
   ID3D11RenderTargetView* view = scene.Get();
   Mirrors::D3D11::SwapViews(game.context.Get(), &view, 1);
   CHECK(view != scene.Get() && keeps(scene));

   // Two threads bind it at once: neither has the game's
   upload(other);
   ComPtr<ID3D11DeviceContext> deferred;
   CheckResult(game.device->CreateDeferredContext(0, &deferred), "CreateDeferredContext");
   ID3D11RenderTargetView *first = other.Get(), *second = other.Get();
   std::thread thread;
   on_blit = [&] {
      thread = std::thread([&] { Mirrors::D3D11::SwapViews(deferred.Get(), &second, 1); });
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
   };
   Mirrors::D3D11::SwapViews(game.context.Get(), &first, 1);
   if (thread.joinable())
      thread.join();
   on_blit = {};
   CHECK(first != other.Get() && second == first && keeps(other));

   // A rule's mirror made again with the scaling's end: the scaled one had the image
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene});
   upload(scene);
   Mirrors::InvalidateScaledMirrors(game.device.Get());
   CHECK(game.GetMirror(scene).size == RENDER && keeps(scene));

   // A copy into a part of a texture that gets a scaled mirror for it
   const auto target = game.Create(RULE), plain = game.Create(PLAIN);
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene});
   upload(target);
   const D3D11_BOX box = {0, 0, 0, 4, 4, 1};
   game.CopyRegion(game.GetResource(target), 16, 8, game.GetResource(scene), &box);
   CHECK(game.GetMirror(target).size == OUTPUT && keeps(target));

   // A blended draw over it: the image is still there under it. Not one that covers all of it.
   for (const bool blended : {true, false})
   {
      const auto drawn = game.Create(RULE);
      upload(drawn);
      const Resources::Upgrade::TextureInfo info = *Mirrors::D3D11::Internal::DescribeResource(game.GetResource(drawn).Get());
      Resources::Upgrade::TextureInfo scaled = info;
      scaled.format = UPGRADED;
      scaled.width = OUTPUT.x;
      scaled.height = OUTPUT.y;
      ComPtr<ID3D11BlendState> blend;
      D3D11_BLEND_DESC desc = {};
      desc.RenderTarget[0] = {blended, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
      CheckResult(game.device->CreateBlendState(&desc, &blend), "CreateBlendState");
      ID3D11RenderTargetView* bound = drawn.Get();
      Mirrors::D3D11::SwapViews(game.context.Get(), &bound, 1);
      game.context->OMSetRenderTargets(1, &bound, nullptr);
      game.context->OMSetBlendState(blend.Get(), nullptr, 0xFFFFFFFF);
      const D3D11_VIEWPORT viewport = {0.f, 0.f, float(RENDER.x), float(RENDER.y), 0.f, 1.f};
      game.context->RSSetViewports(1, &viewport);
      bool loaded = false;
      on_blit = [&] { loaded = true; };
      CHECK(Mirrors::D3D11::Internal::MaterializeChainMirror(game.device.Get(), game.GetResource(drawn).Get(), info, scaled, {Resources::Chains::OriginKind::IndirectChain, OTHER}));
      on_blit = {};
      CHECK(loaded == blended && (!blended || keeps(drawn)));
      game.context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   }
}

void TestD3D11NewTextures()
{
   // A new texture doesn't get the mirror another had, with its image
   D3D11Game game;
   const auto scene = game.Create(RULE);
   game.Upload(game.GetResource(scene), {0, 0, 0, RENDER.x, RENDER.y, 1}, [](UINT, UINT) { return 255; });
   Scaling::Begin(game.device.Get());
   game.DrawScaled({scene}); // Its own mirror is free now
   for (int i = 0; i < 3; i++)
      game.Present();
   const auto created = game.Create(RULE);
   CHECK(Scaling::GetStats(game.device.Get()).pool_size > 0 && game.Read(game.GetResource(created), 63, 31) == 0);
}

void TestReleasedTargets()
{
   // The game releases what it bound: the mirror and its view stay in the context, without what they were made for
   D3D11Game game;
   auto scene = game.Create(RULE);
   const auto kept = game.Create(RULE);
   Scaling::Begin(game.device.Get());
   game.DrawScaled({kept});
   game.DrawScaled({scene});
   ComPtr<ID3D11RenderTargetView> bound;
   game.context->OMGetRenderTargets(1, &bound, nullptr);
   const ComPtr<ID3D11Resource> mirror = game.GetResource(bound);
   CHECK(Mirrors::D3D11::FindOriginalView(bound.Get()) == scene.Get() && Mirrors::FindOriginal(mirror.Get()) == game.GetResource(scene).Get());
   scene.Reset();
   game.context->Flush(); // Destroyed now
   CHECK(!Mirrors::D3D11::FindOriginalView(bound.Get()) && !Mirrors::FindOriginal(mirror.Get()));

   // One that was only replaced still names it
   const ComPtr<ID3D11Resource> kept_texture = game.GetResource(kept);
   const ComPtr<ID3D11Resource> replaced = Mirrors::FindMirror(kept_texture.Get());
   Mirrors::InvalidateScaledMirrors(game.device.Get());
   CHECK(Mirrors::FindMirror(kept_texture.Get()) != replaced.Get() && Mirrors::FindOriginal(replaced.Get()) == kept_texture.Get());
}

template <typename Game>
void TestResolutionChange()
{
   // A mirror asked for in the frame before the change isn't made in the old size
   Game game;
   const auto texture = game.Create(PLAIN);
   game.Present();
   Scaling::Begin(game.device.Get());
   game.Queue(texture);
   output = {256, 128};
   game.Present();
   CHECK(game.GetMirror(texture) == Target{});
   Scaling::Begin(game.device.Get());
   game.Queue(texture);
   game.Present();
   CHECK(game.GetMirror(texture).size == output);
   output = OUTPUT;
}

// A mirror's descriptor leads to one of the game's as long as it stands for any
void TestD3D12OriginalHandles()
{
   namespace Descriptors = Mirrors::D3D12;
   D3D12Game game;
   const D3D12Game::Texture seed = game.Create(RULE), other = game.Create(NARROW);
   const D3D12_CPU_DESCRIPTOR_HANDLE mirror = Descriptors::FindMirrorHandle(seed.view);
   CHECK(mirror.ptr && Descriptors::FindOriginalHandle(mirror).ptr == seed.view.ptr);
   const D3D12Game::Texture copy = game.CopyView(seed);
   CHECK(Descriptors::FindMirrorHandle(copy.view).ptr == mirror.ptr);
   game.CopyView(seed.view, other.view);
   CHECK(!Descriptors::FindMirrorHandle(seed.view).ptr);
   CHECK(Descriptors::FindOriginalHandle(mirror).ptr == copy.view.ptr);
   game.CopyView(copy.view, other.view);
   CHECK(!Descriptors::FindOriginalHandle(mirror).ptr);
}

// The game copies descriptors that no shader uses anymore while another thread releases their texture
void TestD3D12CopyDuringRelease()
{
   constexpr UINT COUNT = 16;
   constexpr uint32_t ROUNDS = 6'000;
   constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
   constexpr D3D12_RESOURCE_DESC DESC = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = 4, .Height = 4, .DepthOrArraySize = 1, .MipLevels = 1, .Format = PLAIN, .SampleDesc = {1, 0}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
   D3D12Game game;
   const SIZE_T increment = game.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
   const D3D12_CPU_DESCRIPTOR_HANDLE source = game.heap->GetCPUDescriptorHandleForHeapStart(), destination = {source.ptr + COUNT * increment};
   std::atomic<uint32_t> asked = 0, copied = 0;
   std::jthread copies([&] {
      for (uint32_t round = 1; round <= ROUNDS; round++)
      {
         while (asked != round)
            YieldProcessor();
         Mirrors::D3D12::TrackCopiedDescriptors(game.device.Get(), destination, source, COUNT, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, true, true);
         copied = round;
      }
   });
   uint32_t left = 0;
   for (uint32_t round = 1; round <= ROUNDS; round++)
   {
      ComPtr<ID3D12Resource> texture;
      CheckResult(game.device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &DESC, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&texture)), "CreateCommittedResource");
      for (UINT i = 0; i < COUNT; i++)
         Mirrors::D3D12::TrackView(game.device.Get(), {source.ptr + i * increment}, Mirrors::D3D12::ViewKind::RenderTarget, texture.Get(), nullptr, true);
      asked = round;
      for (uint32_t i = 0; i < round % 64 * 4; i++)
         YieldProcessor();
      texture.Reset();
      while (copied != round)
         YieldProcessor();
      for (UINT i = 0; i < COUNT; i++)
         left += Mirrors::D3D12::Internal::FindUnmirroredViewResource(destination.ptr + i * increment) != nullptr;
   }
   CHECK(left == 0);
}

void TestD3D11Samplers()
{
   namespace Samplers = Resources::Samplers::D3D11;
   D3D11Game game;
   constexpr D3D11_SAMPLER_DESC DESC = {.Filter = D3D11_FILTER_ANISOTROPIC, .AddressU = D3D11_TEXTURE_ADDRESS_WRAP, .AddressV = D3D11_TEXTURE_ADDRESS_WRAP, .AddressW = D3D11_TEXTURE_ADDRESS_WRAP, .MaxAnisotropy = 16, .ComparisonFunc = D3D11_COMPARISON_NEVER, .MaxLOD = D3D11_FLOAT32_MAX};
   ComPtr<ID3D11SamplerState> sampler;
   CheckResult(game.device->CreateSamplerState(&DESC, &sampler), "CreateSamplerState");
   ID3D11SamplerState* const address = sampler.Get();
   const auto bind = [&] {
      ID3D11SamplerState* bound = address;
      Samplers::SwapSamplers(game.context.Get(), ShaderStage::Pixel, 0, 1, &bound);
      return bound;
   };
   const auto get_bias = [&] {
      D3D11_SAMPLER_DESC desc = {};
      bind()->GetDesc(&desc);
      return desc.MipLODBias;
   };
   CHECK(bind() == address);
   Samplers::TrackSampler(game.device.Get(), DESC, address);
   CHECK(bind() == address);
   for (const float offset : {-1.f, -2.f, 0.f, -1.f})
   {
      lod_bias_offset = offset;
      sampler_generation++;
      Samplers::RefreshMirrors(game.device.Get());
      CHECK(get_bias() == offset);
      CHECK((bind() == address) == (offset == 0.f));
   }
   Samplers::ForgetContextState(game.context.Get());
   // A wrapper may bind one that is gone
   sampler.Reset();
   CHECK(bind() == address);
   lod_bias_offset = 0.f;
}

template <typename Game>
void Run(const char* api)
{
   std::printf("%s\n", api);
   TestRuleMirrors<Game>();
   TestBackBuffer<Game>();
   TestMultipleTargets<Game>();
   TestIntegerTargets<Game>();
   TestUpgradedSeeds<Game>();
   TestKeptViewports<Game>();
   TestCustomDimensions<Game>();
   TestResolutionChange<Game>();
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
   std::setvbuf(stdout, nullptr, _IONBF, 0); // A crash leaves what failed before it
   bound_shaders.shaders[size_t(ShaderStage::Pixel)] = &shader;
   pipeline.shaders[size_t(ShaderStage::Pixel)] = &shader;
   SetRules({48, 48});
   Resources::Chains::SetOptions({.mode = Resources::Chains::Mode::DirectAndIndirect, .seeds = {{SEED, {.rtv_slots = {0}, .uav_slots = {0}, .scale = true}}}});
   Scaling::SetOptions({.mode = Scaling::Mode::ResourcesAndViewports});
   TestRects();
   Run<D3D11Game>("D3D11");
   TestD3D11UpgradedDispatchSeeds();
   TestD3D11PixelShaderWrites();
   TestD3D11ChainSources();
   TestD3D11MixedTargets();
   TestD3D11Depth(DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT});
   TestD3D11Depth(DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_D24_UNORM_S8_UINT, {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_X24_TYPELESS_G8_UINT});
   TestD3D11Depth(DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_D16_UNORM, {DXGI_FORMAT_R16_UNORM});
   TestD3D11Copies();
   TestReleasedTargets();
   TestD3D11Contents();
   TestD3D11NewTextures();
   TestD3D11Samplers();
   Run<D3D12Game>("D3D12");
   TestD3D12KeptSizes();
   TestD3D12Depth();
   TestD3D12Copies();
   TestD3D12CopiedViews();
   TestD3D12OriginalHandles();
   TestD3D12CopyDuringRelease();
   TestVulkanSizes();
   std::printf("%d failed\n", failures);
   return failures;
}
