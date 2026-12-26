// Core's XeGTAO and GT-VBAO on D3D12 against its own D3D11 path, both on WARP: every count of denoise passes, with and without a history and motion
// vectors, the history's restarts and a new size. Core's services are the stubs below. D3D12Check.py builds and runs it. The exit code is the
// failure count. (VulkanDrawTest's effects runs compare D3D11 with Vulkan.)
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include <d3d11.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "Draw/D3D11/D3D11Draw.hpp"
#include "Effects/XeGTAO/D3D11/D3D11XeGTAO.hpp"
#include "Effects/XeGTAO/D3D12/D3D12XeGTAO.hpp"
#include "Effects/XeGTAO/XeGTAOModule.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/HookScope.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/D3D12/D3D12Variants.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/Shaders.hpp"
#include "Trace/Trace.hpp"

using namespace Luma;
using Microsoft::WRL::ComPtr;
namespace XeGTAO = Effects::XeGTAO;

namespace {
struct Compiled
{
   uint64_t name = 0;
   std::shared_ptr<Shaders::CompiledShader> shader;
   Shaders::D3D11::Live live;
};

std::filesystem::path shaders_folder;
std::vector<Compiled> compiled;
std::vector<ComPtr<IUnknown>> retained; // Until the list has executed
std::map<uint64_t, Resources::Database::D3D11::Texture> textures;
int failures = 0;

void CheckResult(HRESULT result, const char* what)
{
   if (SUCCEEDED(result))
      return;
   printf("%s failed (0x%08lX)\n", what, result);
   exit(1);
}

struct Include : ID3DInclude
{
   HRESULT __stdcall Open(D3D_INCLUDE_TYPE, const char* name, const void*, const void** data, UINT* size) override
   {
      std::ifstream file(shaders_folder / name, std::ios::binary);
      if (!file)
         file.open(shaders_folder / "Includes" / "Effects" / name, std::ios::binary); // Next to the one that includes it
      if (!file)
         return E_FAIL;
      const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
      char* copy = new char[text.size()];
      memcpy(copy, text.data(), text.size());
      *data = copy;
      *size = UINT(text.size());
      return S_OK;
   }

   HRESULT __stdcall Close(const void* data) override
   {
      delete[] static_cast<const char*>(data);
      return S_OK;
   }
};
} // namespace

// ---- Core's services ----

namespace Luma {
bool Settings::IsEnabled() { return true; }

void Shaders::Files::AddCustom(const CustomShader& custom)
{
   std::vector<D3D_SHADER_MACRO> defines;
   std::vector<std::string> texts;
   texts.reserve(custom.defines.size() * 2);
   for (const auto& [name, value] : custom.defines)
   {
      texts.emplace_back(name);
      texts.emplace_back(value);
      defines.push_back({texts[texts.size() - 2].c_str(), texts.back().c_str()});
   }
   defines.push_back({});
   Include include;
   ComPtr<ID3DBlob> code, errors;
   const HRESULT result = D3DCompileFromFile((shaders_folder / custom.file).c_str(), defines.data(), &include, std::string(custom.entry).c_str(), std::string(custom.target).c_str(), D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
   if (FAILED(result) && errors)
      printf("%s\n", static_cast<const char*>(errors->GetBufferPointer()));
   CheckResult(result, "D3DCompileFromFile");
   Compiled& shader = compiled.emplace_back(Utils::Hash::Name(custom.name), std::make_shared<CompiledShader>());
   const uint8_t* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
   shader.shader->bytecode.assign(bytes, bytes + code->GetBufferSize());
}

std::shared_ptr<Shaders::Store> Shaders::GetStore(Device)
{
   static const auto store = std::make_shared<Store>(Api::D3D12);
   return store;
}

void Shaders::Variants::D3D12::RestorePipeline(ID3D12GraphicsCommandList*) {}

#if DEVELOPMENT || TEST
void Trace::Capture::RecordLumaPass(ID3D12GraphicsCommandList*, std::string_view, ShaderStage) {}
#endif

namespace Hooks {
Scope::Guard::Guard() {}

Scope::Guard::~Guard() {}

void Lifetime::D3D12::Replace(RetainedObject& object, ComPtr<IUnknown> replacement) { object.object = std::move(replacement); }

IUnknown* Lifetime::D3D12::Reference(ID3D12GraphicsCommandList*, RetainedObject& object) { return retained.emplace_back(object.object).Get(); }
} // namespace Hooks

namespace Resources::Database {
std::optional<uint32_t> Register(Entry) { return 0; }

uint32_t GetCount() { return 0; }

std::string_view GetName(uint64_t) { return {}; }

std::optional<uint32_t> Find(uint64_t name)
{
   for (uint32_t i = 0; i < compiled.size(); i++)
   {
      if (compiled[i].name == name)
         return i;
   }
   return std::nullopt;
}

ShaderState GetShader(const Shaders::Store&, uint32_t index) { return {.compiled = compiled[index].shader}; }

const Shaders::D3D11::Live* D3D11::GetShader(ID3D11Device*, uint64_t name)
{
   const auto index = Find(name);
   return index ? &compiled[*index].live : nullptr;
}

std::optional<D3D11::Texture> GetTexture(ID3D11Device* device, uint64_t name, UINT width, UINT height, DXGI_FORMAT format, UINT bind_flags)
{
   D3D11::Texture& texture = textures[name];
   D3D11_TEXTURE2D_DESC desc = {};
   if (texture.resource)
      texture.resource->GetDesc(&desc);
   texture.created = desc.Width != width || desc.Height != height;
   if (texture.created)
   {
      desc = {width, height, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, bind_flags};
      CheckResult(device->CreateTexture2D(&desc, nullptr, texture.resource.ReleaseAndGetAddressOf()), "CreateTexture2D");
      CheckResult(device->CreateShaderResourceView(texture.resource.Get(), nullptr, texture.srv.ReleaseAndGetAddressOf()), "CreateShaderResourceView");
      CheckResult(device->CreateUnorderedAccessView(texture.resource.Get(), nullptr, texture.uav.ReleaseAndGetAddressOf()), "CreateUnorderedAccessView");
   }
   return texture;
}

void D3D12::NamePipeline(ID3D12PipelineState*, uint64_t) {}

void D3D12::RestoreListState(ID3D12GraphicsCommandList*) {}
} // namespace Resources::Database

void Draw::D3D11::Save(ID3D11DeviceContext*, StateStack&) {}

void Draw::D3D11::Restore(ID3D11DeviceContext* context, const StateStack&) { context->ClearState(); }
} // namespace Luma

namespace {
// Of one frame. All are R32G32B32A32_FLOAT but for the output.
struct Images
{
   uint32_t width, height;
   std::vector<float> depth, normals, motion;
};

Images MakeImages(uint32_t width, uint32_t height, int frame)
{
   Images images = {width, height};
   for (uint32_t y = 0; y < height; y++)
   {
      for (uint32_t x = 0; x < width; x++)
      {
         // Boxes in front of a wall, some of which move to the right
         const uint32_t moved = y < height / 2 ? x + 2 * (100 - frame) : x;
         const bool is_box = (moved / 24 + y / 24) % 3 == 0;
         const float depth = is_box ? 4.7f : 5.f + 0.002f * float(x);
         images.depth.insert(images.depth.end(), {depth, 0.f, 0.f, 0.f});
         images.normals.insert(images.normals.end(), {0.f, 0.f, -1.f, 0.f});
         const bool moves = is_box && y < height / 2;
         images.motion.insert(images.motion.end(), {moves ? -2.f / float(width) : 65504.f, moves ? 0.f : 65504.f, 0.f, 0.f});
      }
   }
   return images;
}

struct Case
{
   XeGTAO::Params params;
   std::optional<XeGTAO::Temporal> temporal;
   bool has_normals = false, has_motion = false;
};

class D3D11
{
public:
   D3D11()
   {
      CheckResult(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "D3D11CreateDevice");
      for (Compiled& shader : compiled)
      {
         ComPtr<ID3D11ComputeShader> object;
         CheckResult(device->CreateComputeShader(shader.shader->bytecode.data(), shader.shader->bytecode.size(), nullptr, &object), "CreateComputeShader");
         shader.live = {object, shader.shader};
      }
   }

   ~D3D11() { XeGTAO::D3D11::ReleaseDeviceObjects(device.Get()); }

   std::vector<uint8_t> Draw(const Images& images, const Case& test)
   {
      const auto depth = Upload(images, images.depth), normals = Upload(images, images.normals), motion = Upload(images, images.motion);
      D3D11_TEXTURE2D_DESC desc = {images.width, images.height, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS};
      ComPtr<ID3D11Texture2D> output, staging;
      ComPtr<ID3D11UnorderedAccessView> view;
      CheckResult(device->CreateTexture2D(&desc, nullptr, &output), "CreateTexture2D");
      CheckResult(device->CreateUnorderedAccessView(output.Get(), nullptr, &view), "CreateUnorderedAccessView");
      desc.Usage = D3D11_USAGE_STAGING;
      desc.BindFlags = 0;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      CheckResult(device->CreateTexture2D(&desc, nullptr, &staging), "CreateTexture2D");
      if (!XeGTAO::D3D11::Draw(context.Get(), depth.Get(), view.Get(), test.params, test.has_normals ? normals.Get() : nullptr, test.temporal ? &*test.temporal : nullptr, test.has_motion ? motion.Get() : nullptr))
         return {};
      context->CopyResource(staging.Get(), output.Get());
      D3D11_MAPPED_SUBRESOURCE mapped;
      CheckResult(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Map");
      std::vector<uint8_t> result;
      for (uint32_t y = 0; y < images.height; y++)
      {
         const uint8_t* row = static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch;
         result.insert(result.end(), row, row + images.width);
      }
      context->Unmap(staging.Get(), 0);
      return result;
   }

private:
   ComPtr<ID3D11ShaderResourceView> Upload(const Images& images, const std::vector<float>& texels)
   {
      const D3D11_TEXTURE2D_DESC desc = {images.width, images.height, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE};
      const D3D11_SUBRESOURCE_DATA data = {texels.data(), images.width * 16};
      ComPtr<ID3D11Texture2D> texture;
      ComPtr<ID3D11ShaderResourceView> view;
      CheckResult(device->CreateTexture2D(&desc, &data, &texture), "CreateTexture2D");
      CheckResult(device->CreateShaderResourceView(texture.Get(), nullptr, &view), "CreateShaderResourceView");
      return view;
   }

   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;
};

class D3D12
{
public:
   D3D12()
   {
      ComPtr<ID3D12Debug> debug;
      has_debug_layer = SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)));
      if (has_debug_layer)
         debug->EnableDebugLayer();
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter> adapter;
      CheckResult(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
      CheckResult(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
      CheckResult(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
      constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
      CheckResult(device->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
      CheckResult(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
   }

   ~D3D12() { XeGTAO::D3D12::ReleaseDeviceObjects(device.Get()); }

   std::vector<uint8_t> Draw(const Images& images, const Case& test)
   {
      ComPtr<ID3D12CommandAllocator> allocator;
      ComPtr<ID3D12GraphicsCommandList> list;
      CheckResult(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
      CheckResult(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
      const auto depth = Upload(list.Get(), images, images.depth), normals = Upload(list.Get(), images, images.normals), motion = Upload(list.Get(), images, images.motion);
      const auto output = CreateTexture(images, DXGI_FORMAT_R8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      const bool drew = XeGTAO::D3D12::Draw(list.Get(), depth.Get(), output.Get(), test.params, test.has_normals ? normals.Get() : nullptr, DXGI_FORMAT_UNKNOWN, test.temporal ? &*test.temporal : nullptr, test.has_motion ? motion.Get() : nullptr);
      Transition(list.Get(), output.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
      const uint32_t pitch = (images.width + 255) & ~255u;
      const auto readback = CreateBuffer(uint64_t(pitch) * images.height, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
      const D3D12_TEXTURE_COPY_LOCATION from = {output.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION to = {readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      to.PlacedFootprint = {0, {DXGI_FORMAT_R8_UNORM, images.width, images.height, 1, pitch}};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      CheckResult(list->Close(), "Close");
      ID3D12CommandList* lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      CheckResult(queue->Signal(fence.Get(), ++signaled), "Signal");
      CheckResult(fence->SetEventOnCompletion(signaled, nullptr), "SetEventOnCompletion");
      retained.clear();
      uploads.clear();
      if (!drew)
         return {};
      void* mapped = nullptr;
      CheckResult(readback->Map(0, nullptr, &mapped), "Map");
      std::vector<uint8_t> result;
      for (uint32_t y = 0; y < images.height; y++)
      {
         const uint8_t* row = static_cast<const uint8_t*>(mapped) + size_t(y) * pitch;
         result.insert(result.end(), row, row + images.width);
      }
      return result;
   }

   // The debug layer's, -1 without it
   int CountErrors()
   {
      ComPtr<ID3D12InfoQueue> messages;
      if (!has_debug_layer || FAILED(device.As(&messages)))
         return -1;
      int errors = 0;
      for (UINT64 i = 0; i < messages->GetNumStoredMessages(); i++)
      {
         SIZE_T size = 0;
         messages->GetMessage(i, nullptr, &size);
         std::vector<char> storage(size);
         auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
         messages->GetMessage(i, message, &size);
         if (message->Severity <= D3D12_MESSAGE_SEVERITY_WARNING && errors++ < 5)
            printf("  %s\n", message->pDescription);
      }
      return errors;
   }

private:
   ComPtr<ID3D12Resource> CreateTexture(const Images& images, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
   {
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = images.width, .Height = images.height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {1, 0}, .Flags = flags};
      ComPtr<ID3D12Resource> texture;
      CheckResult(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&texture)), "CreateCommittedResource");
      return texture;
   }

   ComPtr<ID3D12Resource> CreateBuffer(uint64_t size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state)
   {
      const D3D12_HEAP_PROPERTIES heap = {.Type = type};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {1, 0}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
      ComPtr<ID3D12Resource> buffer;
      CheckResult(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&buffer)), "CreateCommittedResource");
      return buffer;
   }

   static void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
   {
      D3D12_RESOURCE_BARRIER barrier = {.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
      barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
      list->ResourceBarrier(1, &barrier);
   }

   ComPtr<ID3D12Resource> Upload(ID3D12GraphicsCommandList* list, const Images& images, const std::vector<float>& texels)
   {
      const uint32_t pitch = (images.width * 16 + 255) & ~255u;
      const auto buffer = uploads.emplace_back(CreateBuffer(uint64_t(pitch) * images.height, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ));
      void* mapped = nullptr;
      CheckResult(buffer->Map(0, nullptr, &mapped), "Map");
      for (uint32_t y = 0; y < images.height; y++)
         memcpy(static_cast<char*>(mapped) + size_t(y) * pitch, texels.data() + size_t(y) * images.width * 4, images.width * 16);
      const auto texture = uploads.emplace_back(CreateTexture(images, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST));
      const D3D12_TEXTURE_COPY_LOCATION to = {texture.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      D3D12_TEXTURE_COPY_LOCATION from = {buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
      from.PlacedFootprint = {0, {DXGI_FORMAT_R32G32B32A32_FLOAT, images.width, images.height, 1, pitch}};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      Transition(list, texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      return texture;
   }

   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12Fence> fence;
   std::vector<ComPtr<ID3D12Resource>> uploads; // And the textures, until they were read
   uint64_t signaled = 0;
   bool has_debug_layer = false;
};

void Report(const std::string& name, bool passed, const std::string& detail)
{
   printf("%s %s: %s\n", passed ? "ok  " : "FAIL", name.c_str(), detail.c_str());
   failures += !passed;
}
} // namespace

int main(int, char** arguments)
{
   shaders_folder = arguments[1];
   XeGTAO::SetEnabled(true);
   XeGTAO::RegisterShaders();
   constexpr int FRAMES = 6;
   {
      D3D11 d3d11;
      D3D12 d3d12;
      uint32_t noise = 0;
      for (const auto& [width, height] : {std::pair(200u, 120u), std::pair(333u, 187u)})
      {
         for (const auto mode : {XeGTAO::Mode::XeGTAO, XeGTAO::Mode::GTVBAO})
         {
            for (uint32_t passes = 0; passes < 4; passes++)
            {
               for (int history = 0; history < 3; history++) // Without one, with one, with motion vectors
               {
                  int largest = 0;
                  size_t different = 0, refused = 0, changed = 0;
                  std::vector<uint8_t> last;
                  for (int frame = 0; frame < (history ? FRAMES : 1); frame++)
                  {
                     const Images images = MakeImages(width, height, frame);
                     Case test = {.has_normals = passes % 2 == 0, .has_motion = history == 2};
                     test.params = {.width = width, .height = height, .depth_unpack = XeGTAO::DepthUnpack::Linear, .mode = mode, .denoise_passes = passes, .noise_index = ++noise};
                     test.params.SetFov(1.f, float(width) / float(height));
                     if (history)
                     {
                        test.temporal = {.previous_ndc_to_view_mul = test.params.ndc_to_view_mul, .reset = frame == 0};
                        test.temporal->view_to_previous[3] = 0.01f;
                     }
                     const std::vector<uint8_t> expected = d3d11.Draw(images, test), found = d3d12.Draw(images, test);
                     refused += expected.empty() || found.empty();
                     for (size_t i = 0; i < std::min(expected.size(), found.size()); i++)
                     {
                        const int difference = std::abs(int(expected[i]) - int(found[i]));
                        largest = std::max(largest, difference);
                        different += difference > 1;
                     }
                     changed += *std::ranges::min_element(found) < 200 && found != last;
                     last = found;
                  }
                  constexpr const char* HISTORIES[] = {"no history", "a history", "a history with motion vectors"};
                  Report(std::to_string(width) + "x" + std::to_string(height) + (mode == XeGTAO::Mode::GTVBAO ? " GT-VBAO, " : " XeGTAO, ") + std::to_string(passes) + " passes, " + HISTORIES[history],
                     refused == 0 && different == 0 && changed == (history ? FRAMES : 1), "up to " + std::to_string(largest) + " steps from D3D11's, " + std::to_string(different) + " pixels by more than one, " + std::to_string(refused) + " refused");
               }
            }
         }
      }
      const int errors = d3d12.CountErrors();
      Report("the debug layer", errors <= 0, errors < 0 ? "not installed" : std::to_string(errors) + " errors and warnings");
   }
   printf("%d failed\n", failures);
   return failures;
}
