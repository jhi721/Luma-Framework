// What Resources::Database finds of the game's D3D12 bindings (TagBoundSRV, ReadBoundCBuffer) by slot, register space and stage, in descriptor
// tables and root descriptors. On WARP, nothing is executed. Core's services are the stubs below. "Run.cmd" builds and runs it. The exit code is
// the failure count.
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <span>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <DDSTextureLoader12.h>

#include "DeviceData/DeviceData.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D12/D3D12Descriptors.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12Mirrors.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceMirrors.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/Resources.hpp"
#include "Resources/TextureLoader.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D12/D3D12Database.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;
namespace Database = Resources::Database;
namespace Descriptors = Resources::Descriptors::D3D12;

namespace {
Shaders::Database::D3D12::RootLayout layout; // Of every root signature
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

bool Settings::IsEnabled() { return true; }

FrameInfo DeviceData::GetFrameInfo() const { return {}; }

void DeviceData::SetPresentedFrame(const FrameInfo&, bool) {}

DeviceData* Devices::Find(Device) { return nullptr; }

Hooks::Scope::Guard::Guard() {}

Hooks::Scope::Guard::~Guard() {}

const Shaders::Database::D3D12::RootLayout* Shaders::Database::D3D12::FindRootLayout(ID3D12RootSignature*) { return &layout; }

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

namespace Database {
bool IsRead(const Entry&) { return false; }

bool NeedsUpload(const Upload&, uint64_t) { return false; }

bool ReplaceIfChanged(Upload&, std::vector<std::byte>&) { return false; }

std::string_view GetName(uint64_t) { return {}; }

std::optional<uint32_t> Find(uint64_t) { return std::nullopt; }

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
constexpr uint64_t NAME = 1;
constexpr UINT SLOT = 1; // Of every binding
constexpr UINT BLOCK = 256; // Of the constant buffer: block i holds the value i
constexpr UINT BLOCKS = 8;

enum Parameter : UINT
{
   SrvTable, // Pixel: t0-t1 of space 0, then t1 of space 2
   CbvTable, // All: b1 of space 1, then of space 6
   RootCbv0, // Vertex: b1 of space 0
   RootCbv2, // Pixel: b1 of space 2
   RootSrv, // Pixel: t1 of space 3
};

void Test(ID3D12Device* device)
{
   const auto create = [&](D3D12_HEAP_TYPE heap_type, const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state) {
      ComPtr<ID3D12Resource> resource;
      const D3D12_HEAP_PROPERTIES heap = {heap_type};
      CheckResult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&resource)), "CreateCommittedResource");
      Descriptors::TrackResource(resource.Get());
      return resource;
   };
   const D3D12_RESOURCE_DESC texture_desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}};
   const D3D12_RESOURCE_DESC buffer_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, BLOCK * BLOCKS, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
   std::array<ComPtr<ID3D12Resource>, 3> textures;
   for (auto& texture : textures)
      texture = create(D3D12_HEAP_TYPE_DEFAULT, texture_desc, D3D12_RESOURCE_STATE_COMMON);
   const ComPtr<ID3D12Resource> buffer = create(D3D12_HEAP_TYPE_UPLOAD, buffer_desc, D3D12_RESOURCE_STATE_GENERIC_READ);
   std::byte* mapped = nullptr;
   CheckResult(buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped)), "Map");
   for (uint32_t i = 0; i < BLOCKS; i++)
      std::memcpy(mapped + i * BLOCK, &i, sizeof(i));
   const auto get_block = [&](uint32_t block) { return buffer->GetGPUVirtualAddress() + uint64_t(block) * BLOCK; };

   ComPtr<ID3D12DescriptorHeap> heap;
   constexpr D3D12_DESCRIPTOR_HEAP_DESC HEAP = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
   CheckResult(device->CreateDescriptorHeap(&HEAP, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
   Descriptors::TrackHeap(device, heap.Get(), HEAP);
   const UINT increment = device->GetDescriptorHandleIncrementSize(HEAP.Type);
   const auto write = [&](uint32_t index, const Descriptors::Descriptor& descriptor) {
      Descriptors::Write({heap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(index) * increment}, descriptor);
   };
   for (uint32_t i = 0; i < textures.size(); i++)
      write(i, {.kind = Descriptors::Kind::ShaderResource, .resource = textures[i].Get()});
   for (uint32_t i = 0; i < 2; i++)
      write(3 + i, {.kind = Descriptors::Kind::ConstantBuffer, .has_desc = true, .desc = {.constant_buffer = {get_block(1 + i), BLOCK}}});

   layout.parameters = {
      {.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
         .visibility = D3D12_SHADER_VISIBILITY_PIXEL,
         .ranges = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, SLOT, 2, 2}}},
      {.type = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE, .ranges = {{D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, SLOT, 1, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1, SLOT, 6, 1}}},
      {.type = D3D12_ROOT_PARAMETER_TYPE_CBV, .visibility = D3D12_SHADER_VISIBILITY_VERTEX, .shader_register = SLOT, .space = 0},
      {.type = D3D12_ROOT_PARAMETER_TYPE_CBV, .visibility = D3D12_SHADER_VISIBILITY_PIXEL, .shader_register = SLOT, .space = 2},
      {.type = D3D12_ROOT_PARAMETER_TYPE_SRV, .visibility = D3D12_SHADER_VISIBILITY_PIXEL, .shader_register = SLOT, .space = 3},
   };
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
   CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
   const auto get_table = [&](uint32_t index) { return D3D12_GPU_DESCRIPTOR_HANDLE{heap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(index) * increment}; };
   // As the hooks do
   namespace Binds = Database::D3D12;
   Binds::SetRootSignature(list.Get(), false, nullptr);
   Binds::SetRootTable(list.Get(), false, SrvTable, get_table(0));
   Binds::SetRootTable(list.Get(), false, CbvTable, get_table(3));
   Binds::SetRootDescriptor(list.Get(), false, RootCbv0, get_block(3));
   Binds::SetRootDescriptor(list.Get(), false, RootCbv2, get_block(4));
   Binds::SetRootDescriptor(list.Get(), false, RootSrv, get_block(5));

   const auto find = [&](ShaderStage stage, UINT slot, UINT space) { return Database::TagBoundSRV(list.Get(), stage, slot, NAME, Database::Tag::Reference, std::nullopt, space); };
   Check(Database::TagBoundSRV(list.Get(), ShaderStage::Pixel, SLOT, NAME) == textures[1].Get(), "a texture without a space is space 0's");
   Check(find(ShaderStage::Pixel, SLOT, 0) == textures[1].Get(), "and the same with 0");
   Check(find(ShaderStage::Pixel, SLOT, 2) == textures[2].Get(), "the same slot in space 2");
   Check(find(ShaderStage::Pixel, SLOT, 3) == buffer.Get(), "and a root descriptor in space 3");
   Check(!find(ShaderStage::Pixel, 0, 2), "nothing at a slot only space 0 has");
   Check(!find(ShaderStage::Pixel, SLOT, 1), "nor in a space with constant buffers alone");
   Check(!find(ShaderStage::Vertex, SLOT, 2), "nor for a stage that doesn't see it");

   // The block that's read, or -1
   const auto read = [&](ShaderStage stage, UINT space) {
      uint32_t value = 0;
      return Database::ReadBoundCBuffer(list.Get(), stage, SLOT, std::as_writable_bytes(std::span(&value, 1)), space) ? int(value) : -1;
   };
   uint32_t value = 0;
   Check(Database::ReadBoundCBuffer(list.Get(), ShaderStage::Vertex, SLOT, std::as_writable_bytes(std::span(&value, 1))) && value == 3, "constants without a space are space 0's");
   Check(read(ShaderStage::Vertex, 0) == 3, "and the same with 0");
   Check(read(ShaderStage::Pixel, 1) == 1 && read(ShaderStage::Pixel, 6) == 2, "two spaces of one table");
   Check(read(ShaderStage::Pixel, 2) == 4, "a root descriptor in space 2");
   Check(read(ShaderStage::Pixel, 0) == -1, "nothing in space 0 for a stage that doesn't see it");
   Check(read(ShaderStage::Pixel, 3) == -1, "nor in a space with textures alone");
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
   Test(device.Get());
   std::printf("%d failures\n", failures);
   return failures;
}
