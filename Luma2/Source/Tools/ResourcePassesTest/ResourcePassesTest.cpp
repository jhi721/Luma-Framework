// What Draw::D3D12::DrawResources draws into its targets and leaves of the game's state, with Core's own tracking and restoring of that state. On
// WARP, read back. Core's other services are the stubs below. "Run.cmd" builds and runs it. The exit code is the failure count.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>
#include <functional>
#include <memory>
#include <span>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <DirectXPackedVector.h>

#include <DDSTextureLoader12.h>

#include "DeviceData/DeviceData.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Draw/D3D12/D3D12ResourcePasses.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceBindings.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/Resources.hpp"
#include "Resources/TextureLoader.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"
#include "Shaders/D3D12/D3D12RootSignatures.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Utils/Format.hpp"
#include "Utils/Hash.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;
namespace Database = Resources::Database;
using Draw::D3D12::DrawResources;
using Draw::D3D12::PassTarget;
using Draw::D3D12::PassTexture;

namespace {
Shaders::Database::D3D12::RootLayout layout; // Of every root signature
std::shared_ptr<Shaders::Store> store;
std::vector<std::pair<uint64_t, Database::ShaderState>> shaders; // Luma's, by name
ID3D12PipelineState* game_pipeline = nullptr; // The bound one
bool enabled = true; // Luma
int pipelines_made = 0;
int failures = 0;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

void CheckResult(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   std::printf("%s failed (0x%08lX)\n", what, result);
   std::exit(1);
}
} // namespace

// ---- Core's services ----

namespace Luma {
void Log::Write(Level, std::string_view message) { std::printf("  log: %.*s\n", int(message.size()), message.data()); }

bool Settings::IsEnabled() { return enabled; }

FrameInfo DeviceData::GetFrameInfo() const { return {}; }

void DeviceData::SetPresentedFrame(const FrameInfo&, bool) {}

DeviceData* Devices::Find(Device) { return nullptr; }

Hooks::Scope::Guard::Guard() {}

Hooks::Scope::Guard::~Guard() {}

const Shaders::Database::D3D12::RootLayout* Shaders::Database::D3D12::FindRootLayout(ID3D12RootSignature*) { return &layout; }

bool Hooks::Scope::IsActive() { return false; }

void Shaders::Variants::D3D12::RestorePipeline(ID3D12GraphicsCommandList* command_list)
{
   if (game_pipeline)
      command_list->SetPipelineState(game_pipeline);
}

std::shared_ptr<Shaders::Store> Shaders::GetStore(Device) { return store; }

// ---- What the copies and compute passes of D3D12Draw.cpp need, which nothing calls here ----

void Draw::D3D12::ReleaseComputeDeviceObjects(ID3D12Device*) {}

const Shaders::Database::D3D12::RootLayout* Shaders::Database::D3D12::TrackRootSignature(std::span<const uint8_t>, ID3D12RootSignature*, uint32_t, bool, bool, bool) { return nullptr; }

Shaders::RootSignatures::D3D12::Extended Shaders::RootSignatures::D3D12::Extend(std::span<const uint8_t>) { return {}; }

const Shaders::Variants::D3D12::Built* Shaders::Variants::D3D12::GetBound(ID3D12GraphicsCommandList*) { return nullptr; }

Shaders::Variants::D3D12::BoundPipeline Shaders::Variants::D3D12::GetBoundPipeline(ID3D12GraphicsCommandList*) { return {}; }

std::string_view Utils::Format::GetName(uint32_t) { return {}; }

// ---- Resources ----

namespace Resources {
bool Mirrors::IsSwapping() { return false; }

ID3D12Resource* Mirrors::FindMirror(ID3D12Resource*) { return nullptr; }

D3D12_CPU_DESCRIPTOR_HANDLE Mirrors::D3D12::FindOriginalHandle(D3D12_CPU_DESCRIPTOR_HANDLE) { return {}; }

const Pool::Options& Pool::GetOptions()
{
   static const Options options;
   return options;
}

std::filesystem::path Textures::Find(uint32_t) { return {}; }

std::optional<uint32_t> LumaCBuffers::GetRootIndex(uint32_t) { return std::nullopt; }

std::vector<Shaders::Request> LumaCBuffers::GetRequests() { return {}; }

const Bindings::Options& Bindings::GetOptions()
{
   static const Options options;
   return options;
}

namespace Database {
bool IsRead(const Entry&) { return false; }

bool NeedsUpload(const Upload&, uint64_t) { return false; }

bool ReplaceIfChanged(Upload&, std::vector<std::byte>&) { return false; }

// Of each pipeline that is made, to name it
std::string_view GetName(uint64_t)
{
   pipelines_made++;
   return {};
}

std::optional<uint32_t> Find(uint64_t name_hash)
{
   const auto found = std::ranges::find(shaders, name_hash, &std::pair<uint64_t, ShaderState>::first);
   return found != shaders.end() ? std::optional(uint32_t(found - shaders.begin())) : std::nullopt;
}

ShaderPair GetShaderPair(const Shaders::Store&, uint32_t, uint32_t) { return {}; }

std::optional<uint64_t> GetGeneration(Device) { return std::nullopt; }

ShaderState GetShader(const Shaders::Store&, uint32_t index) { return shaders[index].second; }

const Entry& Get(uint32_t)
{
   static const Entry entry;
   return entry;
}

uint32_t GetCount() { return 0; }
} // namespace Database

namespace HeapTail::D3D12 {
std::optional<RingRange> AllocateRing(ID3D12GraphicsCommandList*, ID3D12DescriptorHeap*, uint32_t) { return std::nullopt; }

std::optional<uint32_t> GetGameSize(ID3D12DescriptorHeap*) { return std::nullopt; }

D3D12_GPU_DESCRIPTOR_HANDLE GetRange(ID3D12DescriptorHeap*, uint32_t, uint32_t, uint32_t, const std::function<void(D3D12_CPU_DESCRIPTOR_HANDLE, uint32_t)>&) { return {}; }
} // namespace HeapTail::D3D12

namespace Allocator::D3D12 {
std::optional<ReferencedTexture> ReferenceWithState(ID3D12GraphicsCommandList*, ID3D12Device*, uint64_t, ID3D12Resource*) { return std::nullopt; }

ID3D12Resource* Reference(ID3D12GraphicsCommandList*, ID3D12Device*, uint64_t) { return nullptr; }

std::optional<Texture> Acquire(ID3D12Device*, uint64_t, const TextureDesc&, D3D12_RESOURCE_STATES) { return std::nullopt; }

std::optional<Texture> Find(ID3D12Device*, uint64_t) { return std::nullopt; }

void Invalidate(ID3D12Device*, Database::Invalidation) {}

void ReleaseIdle(ID3D12Device*, uint32_t) {}

void SetState(ID3D12Device*, uint64_t, D3D12_RESOURCE_STATES, ID3D12Resource*) {}
} // namespace Allocator::D3D12
} // namespace Resources
} // namespace Luma

HRESULT __cdecl DirectX::LoadDDSTextureFromFile(ID3D12Device*, const wchar_t*, ID3D12Resource**, std::unique_ptr<uint8_t[]>&, std::vector<D3D12_SUBRESOURCE_DATA>&, size_t, DDS_ALPHA_MODE*, bool*)
{
   return E_NOTIMPL;
}

namespace {
using Color = std::array<float, 4>;

constexpr std::string_view SHADERS = R"(
cbuffer Constants : register(b0) { float4 colors[4]; }
Texture2D source : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position { return float4(id & 1 ? 1 : -1, id & 2 ? -1 : 1, 0, 1); }
void FourPS(out float4 a : SV_Target0, out float4 b : SV_Target1, out float4 c : SV_Target2, out float4 d : SV_Target3)
{
   a = colors[0];
   b = colors[1];
   c = colors[2];
   d = colors[3];
}
float4 SourcePS(float4 position : SV_Position) : SV_Target0 { return source.Load(int3(position.xy, 0)) + colors[0]; }
void GamePS(float4 position : SV_Position, out float4 a : SV_Target0, out float4 b : SV_Target1)
{
   a = source.Load(int3(position.xy, 0));
   b = 2 * a;
}
)";

constexpr Math::uint2 SIZE = {8, 4};
constexpr std::array FORMATS = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R8_UNORM};
constexpr Color CLEARED = {0.f, 0.f, 0.f, 0.f};
constexpr std::array<Color, 4> COLORS = {{{0.5f, -1.f, 2.f, 4.f}, {-3.f, 0.25f, 9.f, 9.f}, {1.5f, 9.f, 9.f, 9.f}, {0.2f, 9.f, 9.f, 9.f}}};

// What a texture of the format holds of the color
Color Keep(DXGI_FORMAT format, Color color)
{
   const size_t channels = format == DXGI_FORMAT_R16G16B16A16_FLOAT || format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 4 : format == DXGI_FORMAT_R16G16_FLOAT ? 2
                                                                                                                                                         : 1;
   std::fill(color.begin() + channels, color.end(), 0.f);
   return color;
}

struct Target
{
   ComPtr<ID3D12Resource> resource;
   DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
   UINT mip = 0;
   D3D12_CPU_DESCRIPTOR_HANDLE view = {}; // The game's

   PassTarget AsResource() const { return {.texture = {.resource = resource.Get(), .first_mip = mip}}; }

   PassTarget AsHandle() const { return {.texture = {.format = format}, .handle = view}; }
};

class Gpu
{
public:
   explicit Gpu(ID3D12Device* used) : device(used)
   {
      constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {D3D12_COMMAND_LIST_TYPE_DIRECT};
      CheckResult(device->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
      CheckResult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
      constexpr D3D12_DESCRIPTOR_HEAP_DESC VIEWS = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 256};
      CheckResult(device->CreateDescriptorHeap(&VIEWS, IID_PPV_ARGS(&views)), "CreateDescriptorHeap");
   }

   // Next to the one before in the heap
   Target CreateTarget(DXGI_FORMAT format, UINT mip = 0)
   {
      Target target = {.format = format, .mip = mip};
      const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, SIZE.x << mip, SIZE.y << mip, 1, UINT16(mip + 1), format, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
         D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
      const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
      CheckResult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&target.resource)), "CreateCommittedResource");
      target.view = {views->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(view_count++) * device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV)};
      D3D12_RENDER_TARGET_VIEW_DESC view = {format, D3D12_RTV_DIMENSION_TEXTURE2D};
      view.Texture2D.MipSlice = mip;
      device->CreateRenderTargetView(target.resource.Get(), &view, target.view);
      return target;
   }

   std::vector<Target> CreateTargets(std::span<const DXGI_FORMAT> formats)
   {
      std::vector<Target> targets;
      for (const DXGI_FORMAT format : formats)
         targets.push_back(CreateTarget(format));
      return targets;
   }

   // Clears the targets, then runs what `record` records. Their pixels after it, in the targets' order.
   std::vector<std::vector<Color>> Run(std::span<const Target> targets, const std::function<void(ID3D12GraphicsCommandList*)>& record)
   {
      ComPtr<ID3D12CommandAllocator> allocator;
      ComPtr<ID3D12GraphicsCommandList> list;
      CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
      CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
      for (const Target& target : targets)
         list->ClearRenderTargetView(target.view, CLEARED.data(), 0, nullptr);
      record(list.Get());
      std::vector<ComPtr<ID3D12Resource>> buffers;
      for (const Target& target : targets)
      {
         const D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, UINT64(PITCH) * SIZE.y, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
         const D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_READBACK};
         CheckResult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffers.emplace_back())), "CreateCommittedResource");
         D3D12_RESOURCE_BARRIER barrier = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
         barrier.Transition = {target.resource.Get(), target.mip, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
         list->ResourceBarrier(1, &barrier);
         D3D12_TEXTURE_COPY_LOCATION destination = {buffers.back().Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
         destination.PlacedFootprint.Footprint = {target.format, SIZE.x, SIZE.y, 1, PITCH};
         D3D12_TEXTURE_COPY_LOCATION source = {target.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
         source.SubresourceIndex = target.mip;
         list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
         list->ResourceBarrier(1, &barrier);
      }
      CheckResult(list->Close(), "Close");
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      CheckResult(queue->Signal(fence.Get(), ++fence_value), "Signal");
      CheckResult(fence->SetEventOnCompletion(fence_value, nullptr), "SetEventOnCompletion");
      CheckResult(device->GetDeviceRemovedReason(), "The device");
      std::vector<std::vector<Color>> pixels;
      for (size_t i = 0; i < targets.size(); i++)
      {
         const std::byte* mapped = nullptr;
         CheckResult(buffers[i]->Map(0, nullptr, const_cast<void**>(reinterpret_cast<const void**>(&mapped))), "Map");
         std::vector<Color>& image = pixels.emplace_back();
         for (UINT y = 0; y < SIZE.y; y++)
         {
            for (UINT x = 0; x < SIZE.x; x++)
               image.push_back(Read(targets[i].format, mapped + size_t(y) * PITCH, x));
         }
         buffers[i]->Unmap(0, nullptr);
      }
      return pixels;
   }

   ID3D12Device* const device;

private:
   static constexpr UINT PITCH = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;

   static Color Read(DXGI_FORMAT format, const std::byte* row, UINT x)
   {
      const auto read_halves = [&](UINT channels) {
         Color color = {};
         std::array<DirectX::PackedVector::HALF, 4> halves = {};
         std::memcpy(halves.data(), row + size_t(x) * channels * sizeof(halves[0]), channels * sizeof(halves[0]));
         for (UINT i = 0; i < channels; i++)
            color[i] = DirectX::PackedVector::XMConvertHalfToFloat(halves[i]);
         return color;
      };
      Color color = {};
      switch (format)
      {
      case DXGI_FORMAT_R16G16B16A16_FLOAT: return read_halves(4);
      case DXGI_FORMAT_R16G16_FLOAT: return read_halves(2);
      case DXGI_FORMAT_R32G32B32A32_FLOAT: std::memcpy(color.data(), row + size_t(x) * sizeof(color), sizeof(color)); return color;
      case DXGI_FORMAT_R32_FLOAT: std::memcpy(color.data(), row + size_t(x) * sizeof(float), sizeof(float)); return color;
      case DXGI_FORMAT_R8_UNORM: return {float(std::to_integer<int>(row[x])) / 255.f};
      default: std::printf("No reader of format %d\n", int(format)); std::exit(1);
      }
   }

   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12Fence> fence;
   UINT64 fence_value = 0;
   ComPtr<ID3D12DescriptorHeap> views;
   UINT view_count = 0;
};

bool IsFilled(std::span<const Color> image, const Color& color)
{
   return std::ranges::all_of(image, [&](const Color& pixel) { return std::ranges::equal(pixel, color, [](float a, float b) { return std::abs(a - b) < 1e-3f; }); });
}

// Each of the targets filled with its color
bool AreFilled(std::span<const Target> targets, std::span<const std::vector<Color>> images, std::span<const Color> colors)
{
   for (size_t i = 0; i < targets.size(); i++)
   {
      if (!IsFilled(images[i], Keep(targets[i].format, colors[i])))
         return false;
   }
   return true;
}

ComPtr<ID3DBlob> Compile(const char* entry, const char* target)
{
   ComPtr<ID3DBlob> code;
   ComPtr<ID3DBlob> errors;
   if (FAILED(D3DCompile(SHADERS.data(), SHADERS.size(), nullptr, nullptr, nullptr, entry, target, 0, 0, &code, &errors)))
   {
      std::printf("%s: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
      std::exit(1);
   }
   return code;
}

void AddShader(uint64_t name, const char* entry, const char* target)
{
   const ComPtr<ID3DBlob> code = Compile(entry, target);
   const auto compiled = std::make_shared<Shaders::CompiledShader>();
   const auto* const bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
   compiled->bytecode.assign(bytes, bytes + code->GetBufferSize());
   shaders.push_back({name, {.compiled = compiled}});
}

// FourPS into the targets, the first as `target`
bool DrawFour(ID3D12GraphicsCommandList* list, std::span<const PassTarget> targets, std::span<const Color> colors = COLORS, const D3D12_RENDER_TARGET_BLEND_DESC& blend = Draw::D3D12::OPAQUE_BLEND)
{
   std::array<uint32_t, 16> constants = {};
   std::memcpy(constants.data(), colors.data(), colors.size_bytes());
   return DrawResources(list,
      {.name = "Four", .vertex_shader = "VS"_h, .pixel_shader = "FourPS"_h, .inputs = {.constants = constants}, .target = targets[0], .more_targets = targets.subspan(1), .viewport_size = SIZE, .blend = blend});
}

std::vector<PassTarget> AsResources(std::span<const Target> targets)
{
   std::vector<PassTarget> pass_targets;
   for (const Target& target : targets)
      pass_targets.push_back(target.AsResource());
   return pass_targets;
}

void TestTargets(Gpu& gpu)
{
   std::printf("Targets\n");
   const std::vector<Target> targets = gpu.CreateTargets(FORMATS);
   // Draws into the first `count`
   const auto draw = [&](size_t count) {
      bool drawn = false;
      const auto images = gpu.Run(targets, [&](ID3D12GraphicsCommandList* list) { drawn = DrawFour(list, std::span<const PassTarget>(AsResources(targets)).first(count)); });
      std::array<Color, 4> expected = {};
      std::copy_n(COLORS.begin(), count, expected.begin());
      return drawn && AreFilled(targets, images, expected);
   };
   Check(draw(4), "four of other formats get their values");
   Check(draw(1), "one alone, the others stay");
   Check(draw(2), "two");

   bool mixed = true;
   for (uint32_t handles = 0; handles < 16; handles++)
   {
      std::vector<PassTarget> pass_targets;
      for (uint32_t i = 0; i < targets.size(); i++)
         pass_targets.push_back(handles & (1 << i) ? targets[i].AsHandle() : targets[i].AsResource());
      bool drawn = false;
      const auto images = gpu.Run(targets, [&](ID3D12GraphicsCommandList* list) { drawn = DrawFour(list, pass_targets); });
      if (drawn && AreFilled(targets, images, COLORS))
         continue;
      std::printf("  handles 0x%x\n", handles);
      mixed = false;
   }
   Check(mixed, "handles and resources in every mix");

   std::vector<Target> mips = targets;
   mips[2] = gpu.CreateTarget(FORMATS[2], 1);
   bool drawn = false;
   auto images = gpu.Run(mips, [&](ID3D12GraphicsCommandList* list) { drawn = DrawFour(list, AsResources(mips)); });
   Check(drawn && AreFilled(mips, images, COLORS), "the mip of one of them");

   // The views of the second pass replace the first's in Luma's heap before the list runs
   std::vector<Target> both = targets;
   both.append_range(gpu.CreateTargets(FORMATS));
   std::array<Color, 8> colors = {};
   std::ranges::copy(COLORS, colors.begin());
   std::ranges::reverse_copy(COLORS, colors.begin() + 4);
   colors[7] = {0.4f}; // R8_UNORM keeps it
   images = gpu.Run(both, [&](ID3D12GraphicsCommandList* list) {
      const std::vector<PassTarget> pass_targets = AsResources(both);
      drawn = DrawFour(list, std::span(pass_targets).first(4)) && DrawFour(list, std::span(pass_targets).subspan(4), std::span(colors).subspan(4));
   });
   Check(drawn && AreFilled(both, images, colors), "two passes of one list");

   D3D12_RENDER_TARGET_BLEND_DESC add = Draw::D3D12::OPAQUE_BLEND;
   add.BlendEnable = TRUE;
   add.DestBlend = add.DestBlendAlpha = D3D12_BLEND_ONE;
   images = gpu.Run(targets, [&](ID3D12GraphicsCommandList* list) { drawn = DrawFour(list, AsResources(targets)) && DrawFour(list, AsResources(targets), COLORS, add); });
   std::array<Color, 4> doubled = COLORS;
   for (Color& color : doubled)
      std::ranges::transform(color, color.begin(), [](float value) { return 2.f * value; });
   Check(drawn && AreFilled(targets, images, doubled), "the blend is of them all");
}

void TestPipelines(Gpu& gpu)
{
   std::printf("Pipelines\n");
   std::vector<Target> targets = gpu.CreateTargets(FORMATS);
   // Of the first `count`: the pipelines it makes, or -1 for wrong pixels
   const auto draw = [&](size_t count) {
      const int before = pipelines_made;
      bool drawn = false;
      const auto images = gpu.Run(targets, [&](ID3D12GraphicsCommandList* list) { drawn = DrawFour(list, std::span<const PassTarget>(AsResources(targets)).first(count)); });
      const std::span<const Target> used = std::span(targets).first(count);
      return drawn && AreFilled(used, images, COLORS) ? pipelines_made - before : -1;
   };
   draw(4);
   Check(draw(4) == 0, "the same formats use the one there is");
   targets[2] = gpu.CreateTarget(DXGI_FORMAT_R32G32B32A32_FLOAT);
   Check(draw(4) == 1, "another format of the third needs its own");
   Check(draw(4) == 0, "once");
   targets[2] = gpu.CreateTarget(FORMATS[2]);
   Check(draw(4) == 0, "and the first one is still there");
   Check(draw(3) == 1, "fewer targets need their own");
}

void TestRefused(Gpu& gpu)
{
   std::printf("Refused\n");
   const std::vector<Target> targets = gpu.CreateTargets(std::array{FORMATS[0], FORMATS[1], FORMATS[2], FORMATS[3], FORMATS[0]});
   const std::vector<PassTarget> valid = AsResources(targets);
   // Also leaves every target as it was
   const auto is_refused = [&](std::span<const PassTarget> pass_targets) {
      bool drawn = false;
      const auto images = gpu.Run(targets, [&](ID3D12GraphicsCommandList* list) { drawn = DrawFour(list, pass_targets); });
      return !drawn && std::ranges::all_of(images, [](const std::vector<Color>& image) { return IsFilled(image, CLEARED); });
   };
   Check(is_refused(valid), "five targets");
   for (size_t i = 0; i < 4; i++)
   {
      std::vector<PassTarget> missing(valid.begin(), valid.begin() + 4);
      missing[i] = {.texture = {.format = FORMATS[i]}};
      Check(is_refused(missing), std::format("neither a handle nor a resource in target {}", i).c_str());
   }
   enabled = false;
   Check(is_refused(std::span(valid).first(4)), "while Luma is off");
   enabled = true;
}

// The game's own draw after Luma's passes, which binds nothing again
void TestState(Gpu& gpu)
{
   std::printf("The game's state\n");
   ID3D12Device* const device = gpu.device;
   const Target source = gpu.CreateTarget(FORMATS[0]);
   const std::vector<Target> game = gpu.CreateTargets(std::array{FORMATS[0], FORMATS[2]});
   const std::vector<Target> luma = gpu.CreateTargets(FORMATS);

   const D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
   D3D12_ROOT_PARAMETER parameter = {D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE};
   parameter.DescriptorTable = {1, &range};
   const D3D12_ROOT_SIGNATURE_DESC root_desc = {1, &parameter};
   ComPtr<ID3DBlob> blob;
   CheckResult(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "D3D12SerializeRootSignature");
   ComPtr<ID3D12RootSignature> root_signature;
   CheckResult(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_signature)), "CreateRootSignature");
   const ComPtr<ID3DBlob> vertex_shader = Compile("VS", "vs_5_0");
   const ComPtr<ID3DBlob> pixel_shader = Compile("GamePS", "ps_5_0");
   D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {root_signature.Get()};
   desc.VS = {vertex_shader->GetBufferPointer(), vertex_shader->GetBufferSize()};
   desc.PS = {pixel_shader->GetBufferPointer(), pixel_shader->GetBufferSize()};
   desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
   desc.SampleMask = UINT_MAX;
   desc.RasterizerState = {.FillMode = D3D12_FILL_MODE_SOLID, .CullMode = D3D12_CULL_MODE_NONE, .DepthClipEnable = TRUE};
   desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
   desc.NumRenderTargets = 2;
   desc.RTVFormats[0] = game[0].format;
   desc.RTVFormats[1] = game[1].format;
   desc.SampleDesc = {1, 0};
   ComPtr<ID3D12PipelineState> pipeline;
   CheckResult(device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&pipeline)), "CreateGraphicsPipelineState");
   constexpr D3D12_DESCRIPTOR_HEAP_DESC HEAP = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
   ComPtr<ID3D12DescriptorHeap> heap;
   CheckResult(device->CreateDescriptorHeap(&HEAP, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
   device->CreateShaderResourceView(source.resource.Get(), nullptr, heap->GetCPUDescriptorHandleForHeapStart());
   layout.parameters = {{.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .ranges = {range}}};

   // The left half
   constexpr D3D12_VIEWPORT VIEWPORT = {0.f, 0.f, float(SIZE.x) / 2.f, float(SIZE.y), 0.f, 1.f};
   constexpr D3D12_RECT SCISSOR = {0, 0, LONG(SIZE.x) / 2, LONG(SIZE.y)};
   constexpr Color TEXEL = {0.25f, 0.5f, 1.f, 2.f};
   std::vector<Target> targets = game;
   targets.append_range(luma);
   // What `draw_luma` returns, and the pixels of the game's targets, then Luma's
   const auto run = [&](const std::function<bool(ID3D12GraphicsCommandList*)>& draw_luma) {
      bool drawn = false;
      auto images = gpu.Run(targets, [&](ID3D12GraphicsCommandList* list) {
         list->ClearRenderTargetView(source.view, TEXEL.data(), 0, nullptr);
         D3D12_RESOURCE_BARRIER barrier = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
         barrier.Transition = {source.resource.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
         list->ResourceBarrier(1, &barrier);
         // And what the hooks record of each
         list->SetDescriptorHeaps(1, heap.GetAddressOf());
         Database::D3D12::SetDescriptorHeaps(list, 1, heap.GetAddressOf());
         list->SetGraphicsRootSignature(root_signature.Get());
         Database::D3D12::SetRootSignature(list, false, root_signature.Get());
         Draw::D3D12::RecordRootSignature(list, root_signature.Get());
         list->SetGraphicsRootDescriptorTable(0, heap->GetGPUDescriptorHandleForHeapStart());
         Database::D3D12::SetRootTable(list, false, 0, heap->GetGPUDescriptorHandleForHeapStart());
         list->SetPipelineState(pipeline.Get());
         Database::D3D12::SetPipelineState(list, pipeline.Get());
         game_pipeline = pipeline.Get();
         list->OMSetRenderTargets(2, &game[0].view, TRUE, nullptr);
         Database::D3D12::SetRenderTargets(list, 2, &game[0].view, TRUE, nullptr);
         Draw::D3D12::RecordRenderTargets(list, 2, &game[0].view, TRUE, nullptr);
         list->RSSetViewports(1, &VIEWPORT);
         Draw::D3D12::RecordViewports(list, 1, &VIEWPORT);
         list->RSSetScissorRects(1, &SCISSOR);
         Draw::D3D12::RecordScissorRects(list, 1, &SCISSOR);
         list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
         Draw::D3D12::RecordTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
         drawn = draw_luma(list);
         list->DrawInstanced(4, 1, 0, 0);
         game_pipeline = nullptr;
         std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
         list->ResourceBarrier(1, &barrier);
      });
      return std::pair(drawn, std::move(images));
   };
   // `outside`: of the game's targets right of its viewport
   const auto is_game_drawn = [&](std::span<const std::vector<Color>> images, std::span<const Color> outside) {
      constexpr Color TWICE = {2.f * TEXEL[0]};
      for (size_t i = 0; i < images[0].size(); i++)
      {
         const bool inside = i % SIZE.x < SIZE.x / 2;
         if (!IsFilled(std::span(images[0]).subspan(i, 1), inside ? TEXEL : outside[0]) || !IsFilled(std::span(images[1]).subspan(i, 1), inside ? TWICE : outside[1]))
            return false;
      }
      return true;
   };
   constexpr std::array<Color, 2> UNTOUCHED = {CLEARED, CLEARED};
   {
      const auto [drawn, images] = run([&](ID3D12GraphicsCommandList* list) { return DrawFour(list, AsResources(luma)); });
      Check(drawn && is_game_drawn(images, UNTOUCHED), "its draw after a pass is as without");
      Check(AreFilled(luma, std::span(images).subspan(2), COLORS), "and isn't in Luma's targets");
   }
   {
      const auto [drawn, images] = run([&](ID3D12GraphicsCommandList* list) {
         const auto bound = Draw::D3D12::GetBoundTargets(list);
         const auto get_bound = [&](UINT i) { return PassTarget{.texture = {.format = game[i].format}, .handle = bound.render_targets[i]}; };
         return bound.render_target_count == 2 && DrawFour(list, std::array{get_bound(0), luma[1].AsResource(), get_bound(1), luma[3].AsResource()});
      });
      Check(drawn && is_game_drawn(images, std::array{COLORS[0], Keep(FORMATS[2], COLORS[2])}), "the same with its own targets in the pass");
      Check(IsFilled(images[3], Keep(FORMATS[1], COLORS[1])) && IsFilled(images[5], Keep(FORMATS[3], COLORS[3])), "beside Luma's");
   }
   {
      const auto [drawn, images] = run([&](ID3D12GraphicsCommandList* list) {
         std::array<uint32_t, 4> constants = {};
         std::memcpy(constants.data(), COLORS[0].data(), sizeof(constants));
         const std::array sources = {PassTexture{.resource = source.resource.Get()}};
         return DrawResources(list,
            {.name = "Source", .vertex_shader = "VS"_h, .pixel_shader = "SourcePS"_h, .inputs = {.sources = sources, .constants = constants}, .target = luma[0].AsResource(), .viewport_size = SIZE});
      });
      Color sum = COLORS[0];
      std::ranges::transform(sum, TEXEL, sum.begin(), std::plus());
      Check(drawn && is_game_drawn(images, UNTOUCHED) && IsFilled(images[2], sum), "and after a pass with one target and a source, in a heap of its own");
   }
   {
      const auto [drawn, images] = run([&](ID3D12GraphicsCommandList* list) { return DrawFour(list, std::array{luma[0].AsResource(), PassTarget{}}); });
      Check(!drawn && is_game_drawn(images, UNTOUCHED) && IsFilled(images[2], CLEARED), "and after a refused one");
   }
}
} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   ComPtr<IDXGIFactory4> factory;
   CheckResult(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
   ComPtr<IDXGIAdapter> warp;
   CheckResult(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)), "EnumWarpAdapter");
   ComPtr<ID3D12Device> device;
   CheckResult(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
   store = std::make_shared<Shaders::Store>(Api::D3D12);
   AddShader("VS"_h, "VS", "vs_5_0");
   AddShader("FourPS"_h, "FourPS", "ps_5_0");
   AddShader("SourcePS"_h, "SourcePS", "ps_5_0");
   Gpu gpu(device.Get());
   TestTargets(gpu);
   TestPipelines(gpu);
   TestRefused(gpu);
   TestState(gpu);
   Draw::D3D12::ReleaseResourcePassObjects(device.Get());
   std::printf("%d failures\n", failures);
   return failures;
}
