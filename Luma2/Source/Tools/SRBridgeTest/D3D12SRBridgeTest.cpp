// The same bridge with a 32 bit D3D12 client: Core's D3D12SRBridge.cpp in a command list of this program, and a client as the Vulkan games' one, which gets the
// fences and the textures from the helper (WARP has no Vulkan, so it opens them in D3D12). With D3D12's debug layer, whose errors are failures, if
// Windows has it (Graphics Tools). The rest is as in SRBridgeTest.cpp.

#include <atomic>
#include <cmath>
#include <cstdio>
#include <format>
#include <map>
#include <string>

#include <DirectXPackedVector.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>

// The session's insides are in its source
#include "Effects/SuperResolution/D3D12/D3D12SRBridge.cpp"
#include "Common.hpp"
#include "Draw/D3D12/D3D12Draw.hpp"
#include "Resources/D3D12/D3D12HeapTail.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Settings/SettingsRegistry.hpp"
#include "Shaders/ShaderStore.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/Trace.hpp"

using namespace Luma::Effects::SR;
namespace Client = D3D12::SRBridge;
namespace Lifetime = Luma::Hooks::Lifetime;
using Microsoft::WRL::ComPtr;

// ---- Core's services ----

namespace {
// WARP crashes in its own compiler with a shader of FSR 3 for D3D12
Type tested = Type::Fsr3;
std::shared_ptr<Luma::Shaders::CompiledShader> copy_depth;
} // namespace

namespace Luma {
bool Settings::IsEnabled() { return true; }

std::shared_ptr<Shaders::Store> Shaders::GetStore(Device)
{
   static const auto store = std::make_shared<Store>(Api::D3D12);
   return store;
}

void Draw::D3D12::Restore(ID3D12GraphicsCommandList*) {}

#if DEVELOPMENT || TEST
void Trace::Capture::RecordLumaPass(ID3D12GraphicsCommandList*, std::string_view, ShaderStage) {}
#endif

namespace Resources {
std::optional<HeapTail::D3D12::RingRange> HeapTail::D3D12::AllocateRing(ID3D12GraphicsCommandList*, ID3D12DescriptorHeap*, uint32_t) { return std::nullopt; }

std::optional<uint32_t> Database::Find(uint64_t) { return 0; }

uint32_t Database::GetCount() { return 1; }

Database::ShaderState Database::GetShader(const Shaders::Store&, uint32_t) { return {.compiled = copy_depth}; }

void Database::D3D12::NamePipeline(ID3D12PipelineState*, uint64_t) {}

void Database::D3D12::RestoreListState(ID3D12GraphicsCommandList*) {}

ID3D12DescriptorHeap* Database::D3D12::GetBoundHeap(ID3D12GraphicsCommandList*) { return nullptr; }
} // namespace Resources
} // namespace Luma

// ---- The owner of the command list ----

namespace {
constexpr D3D12_RESOURCE_STATES READ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, WRITE = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
constexpr auto& BINDINGS = INPUT_BINDINGS<ID3D12Resource>;

struct Owner
{
   static constexpr uint32_t LISTS = 8;
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12Fence> fence;
   ComPtr<ID3D12CommandAllocator> allocators[LISTS];
   ComPtr<ID3D12GraphicsCommandList> list;
   uint64_t value = 0;

   bool Init(IDXGIAdapter* adapter)
   {
      constexpr D3D12_COMMAND_QUEUE_DESC QUEUE = {.Type = D3D12_COMMAND_LIST_TYPE_DIRECT};
      if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))) || FAILED(device->CreateCommandQueue(&QUEUE, IID_PPV_ARGS(&queue))) ||
         FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
         return false;
      for (ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))))
            return false;
      if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))))
         return false;
      Lifetime::SetState<Client::CommandStream>(list.Get(), Client::CommandStream{queue.Get(), [this] { return Submit(); }});
      return true;
   }

   void Wait(uint64_t wanted) const
   {
      if (fence->GetCompletedValue() < wanted)
         fence->SetEventOnCompletion(wanted, nullptr);
   }

   bool Submit()
   {
      if (FAILED(list->Close()))
         return false;
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      Lifetime::D3D12::MoveReferencesToQueue(queue.Get(), 1, lists);
      Lifetime::D3D12::ForgetReferences(list.Get());
      queue->Signal(fence.Get(), ++value);
      Wait(value < LISTS ? 0 : value + 1 - LISTS);
      ID3D12CommandAllocator* const allocator = allocators[value % LISTS].Get();
      return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator, nullptr));
   }

   void Finish()
   {
      CHECK(Submit());
      Wait(value);
   }

   void Barrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) const
   {
      const D3D12_RESOURCE_BARRIER barrier = {.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after}};
      list->ResourceBarrier(1, &barrier);
   }

   ComPtr<ID3D12Resource> CreateTexture(const D3D12_RESOURCE_DESC& desc, D3D12_RESOURCE_STATES state) const
   {
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      ComPtr<ID3D12Resource> texture;
      if (FAILED(device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&texture))))
         CHECK(!"CreateCommittedResource");
      return texture;
   }

   ComPtr<ID3D12Resource> CreateBuffer(uint64_t size, D3D12_HEAP_TYPE type) const
   {
      const D3D12_HEAP_PROPERTIES heap = {.Type = type};
      const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER, .Width = size, .Height = 1, .DepthOrArraySize = 1, .MipLevels = 1, .SampleDesc = {.Count = 1}, .Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
      ComPtr<ID3D12Resource> buffer;
      if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer))))
         CHECK(!"CreateCommittedResource of a buffer");
      return buffer;
   }

   void Upload(ID3D12Resource* texture, const void* pixels, UINT pixel_size, D3D12_RESOURCE_STATES after)
   {
      const D3D12_RESOURCE_DESC desc = texture->GetDesc();
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
      UINT64 size = 0;
      device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &size);
      const ComPtr<ID3D12Resource> buffer = CreateBuffer(size, D3D12_HEAP_TYPE_UPLOAD);
      std::byte* mapped = nullptr;
      buffer->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
      for (UINT y = 0; y < desc.Height; ++y)
         std::memcpy(mapped + size_t(y) * layout.Footprint.RowPitch, static_cast<const std::byte*>(pixels) + y * desc.Width * pixel_size, size_t(desc.Width) * pixel_size);
      buffer->Unmap(0, nullptr);
      const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      const D3D12_TEXTURE_COPY_LOCATION from = {.pResource = buffer.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = layout};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      Barrier(texture, D3D12_RESOURCE_STATE_COPY_DEST, after);
      Finish();
   }

   // Without the rows' padding
   std::vector<std::byte> Read(ID3D12Resource* texture, UINT pixel_size, D3D12_RESOURCE_STATES state)
   {
      const D3D12_RESOURCE_DESC desc = texture->GetDesc();
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout = {};
      UINT64 size = 0;
      device->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &size);
      const ComPtr<ID3D12Resource> buffer = CreateBuffer(size, D3D12_HEAP_TYPE_READBACK);
      const D3D12_TEXTURE_COPY_LOCATION from = {.pResource = texture, .Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
      const D3D12_TEXTURE_COPY_LOCATION to = {.pResource = buffer.Get(), .Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, .PlacedFootprint = layout};
      Barrier(texture, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      Barrier(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, state);
      Finish();
      const std::byte* mapped = nullptr;
      std::vector<std::byte> pixels(size_t(desc.Width) * desc.Height * pixel_size);
      if (FAILED(buffer->Map(0, nullptr, const_cast<void**>(reinterpret_cast<const void**>(&mapped)))))
      {
         CHECK(!"Map");
         return pixels;
      }
      for (UINT y = 0; y < desc.Height; ++y)
         std::memcpy(pixels.data() + y * desc.Width * pixel_size, mapped + size_t(y) * layout.Footprint.RowPitch, size_t(desc.Width) * pixel_size);
      buffer->Unmap(0, nullptr);
      return pixels;
   }
};

// ---- The scene ----

struct Scene
{
   Owner* owner;
   UINT width, height, output_width, output_height;
   ComPtr<ID3D12Resource> color, depth, mvs, output, exposure, mask;

   static D3D12_RESOURCE_DESC GetDesc(UINT width, UINT height, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE)
   {
      return {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = width, .Height = height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = format, .SampleDesc = {.Count = 1}, .Flags = flags};
   }

   ComPtr<ID3D12Resource> Create(UINT w, UINT h, DXGI_FORMAT format, const void* pixels, UINT pixel_size) const
   {
      const ComPtr<ID3D12Resource> texture = owner->CreateTexture(GetDesc(w, h, format), D3D12_RESOURCE_STATE_COPY_DEST);
      owner->Upload(texture.Get(), pixels, pixel_size, READ);
      return texture;
   }

   // The depth is 0.5 everywhere
   Scene(Owner& owner, UINT width, UINT height, UINT output_width, UINT output_height, UINT area_width, UINT area_height, DXGI_FORMAT depth_format = DXGI_FORMAT_R24G8_TYPELESS)
       : owner(&owner), width(width), height(height), output_width(output_width), output_height(output_height)
   {
      const std::vector<DirectX::PackedVector::XMHALF4> pixels = MakeGradient(width, height, area_width, area_height);
      color = Create(width, height, DXGI_FORMAT_R16G16B16A16_FLOAT, pixels.data(), 8);
      const std::vector<uint32_t> zeros(size_t(width) * height, 0);
      mvs = Create(width, height, DXGI_FORMAT_R16G16_FLOAT, zeros.data(), 4);
      mask = Create(width, height, DXGI_FORMAT_R8_UNORM, zeros.data(), 1);
      const float one = 1.f;
      exposure = Create(1, 1, DXGI_FORMAT_R32_FLOAT, &one, 4);
      output = owner.CreateTexture(GetDesc(output_width, output_height, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS), WRITE);
      if (depth_format == DXGI_FORMAT_R32_FLOAT)
      {
         const std::vector<float> depths(size_t(width) * height, 0.5f);
         depth = Create(width, height, depth_format, depths.data(), 4);
         return;
      }
      depth = owner.CreateTexture(GetDesc(width, height, depth_format, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL), D3D12_RESOURCE_STATE_DEPTH_WRITE);
      constexpr D3D12_DESCRIPTOR_HEAP_DESC HEAP = {.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV, .NumDescriptors = 1};
      ComPtr<ID3D12DescriptorHeap> heap;
      CHECK(SUCCEEDED(owner.device->CreateDescriptorHeap(&HEAP, IID_PPV_ARGS(&heap))));
      const D3D12_DEPTH_STENCIL_VIEW_DESC view = {.Format = depth_format == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_D24_UNORM_S8_UINT : DXGI_FORMAT_D32_FLOAT, .ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D};
      owner.device->CreateDepthStencilView(depth.Get(), &view, heap->GetCPUDescriptorHandleForHeapStart());
      owner.list->ClearDepthStencilView(heap->GetCPUDescriptorHandleForHeapStart(), D3D12_CLEAR_FLAG_DEPTH, 0.5f, 0, 0, nullptr);
      owner.Barrier(depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, READ);
      owner.Finish();
   }

   // One texture for both masks, as some games have
   DrawInputs<ID3D12Resource> GetInputs() const { return {output.Get(), color.Get(), mvs.Get(), depth.Get(), exposure.Get(), mask.Get(), mask.Get()}; }

   // The largest difference of an image's first rows from the gradient, away from its borders
   float GetError(ID3D12Resource* image, D3D12_RESOURCE_STATES state, UINT rows) const
   {
      using namespace DirectX::PackedVector;
      const std::vector<std::byte> pixels = owner->Read(image, 8, state);
      float error = 0.f;
      for (UINT y = 16; y < rows - 16; ++y)
         for (UINT x = 16; x < output_width - 16; ++x)
            for (UINT c = 0; c < 3; ++c)
            {
               HALF value = 0;
               std::memcpy(&value, pixels.data() + (size_t(y) * output_width + x) * 8 + c * 2, sizeof(value));
               const float difference = std::abs(XMConvertHalfToFloat(value) - GetGradient((x + 0.5f) / output_width));
               error = difference <= error ? error : difference; // Keeps a NaN
            }
      std::printf("       largest error %f\n", error);
      return error;
   }

   float GetError() const { return GetError(output.Get(), WRITE, output_height); }
};

SettingsData GetSettings(const Scene& scene, UINT area_width, UINT area_height, bool dynamic)
{
   return {.output_width = scene.output_width, .output_height = scene.output_height, .render_width = area_width, .render_height = area_height, .dynamic_resolution = dynamic};
}

DrawParams GetParams(const SettingsData& settings)
{
   static uint64_t frame_index = 0;
   return {.render_width = settings.render_width, .render_height = settings.render_height, .mvs_scale = {float(settings.render_width), float(settings.render_height)}, .vert_fov = 1.f, .pre_exposure = 1.f, .frame_index = frame_index++};
}

// As the module's calls of each frame do. The list isn't finished.
bool DrawFrames(Client::State& state, const Scene& scene, UINT area_width, UINT area_height, bool dynamic, int frames)
{
   ID3D12GraphicsCommandList* const list = scene.owner->list.Get();
   const SettingsData settings = GetSettings(scene, area_width, area_height, dynamic);
   const ULONGLONG start = GetTickCount64();
   std::expected<bool, Refusal> ready = false;
   while (ready && !*ready && Client::Connected(*state.session) && GetTickCount64() - start < 60000)
   {
      const ULONGLONG before = GetTickCount64();
      ready = Client::Prepare(*state.session, list, state.type, settings, GetParams(settings), scene.GetInputs());
      if (GetTickCount64() - before >= 100)
         CHECK(!"a call of Prepare that waits");
      if (ready && !*ready)
         Sleep(16);
   }
   std::printf("       prepared after %llu ms%s\n", GetTickCount64() - start, ready ? "" : (", " + ready.error().reason).c_str());
   if (!ready.value_or(false) || !Client::UpdateSettings(state, list, settings))
      return false;
   for (int i = 0; i < frames; ++i)
   {
      DrawParams params = GetParams(settings);
      params.reset = i == 0;
      if (!Client::Evaluate(state, list, scene.GetInputs(), params))
         return false;
   }
   return true;
}

// What the helper gets of the depth: of the render area, and nothing outside of it
void CheckDepth(const Client::State& state, Owner& owner, UINT area_width, UINT area_height)
{
   const size_t binding = std::ranges::find(BINDINGS, &DrawInputs<ID3D12Resource>::depth_buffer, &InputBinding<ID3D12Resource>::field) - BINDINGS.begin();
   const Client::Surface& surface = state.session->connection->surfaces[binding];
   const std::vector<std::byte> pixels = owner.Read(surface.shared, 4, D3D12_RESOURCE_STATE_COMMON);
   size_t wrong = 0;
   for (UINT y = 0; y < surface.height; ++y)
      for (UINT x = 0; x < surface.width; ++x)
      {
         float value = 0.f;
         std::memcpy(&value, pixels.data() + (size_t(y) * surface.width + x) * 4, sizeof(value));
         wrong += std::abs(value - (x < area_width && y < area_height ? 0.5f : 0.f)) > 1e-4f;
      }
   CHECK(wrong == 0);
}

// The client's shared textures as they're destroyed, which a driver can take tens of milliseconds for
struct Releases
{
   DWORD caller = GetCurrentThreadId();
   int watched = 0;
   std::atomic<int> gone = 0, by_caller = 0;

   void Watch(const Client::State& state)
   {
      for (const Client::Surface& surface : state.session->connection->surfaces)
      {
         if (!surface.shared || surface.width == 1) // The exposure fits the next scene too, so it stays
            continue;
         ComPtr<IUnknown> holder;
         holder.Attach(Luma::Hooks::Lifetime::CreateStateHolder(this, nullptr, [](void* releases, const void*) {
            auto& self = *static_cast<Releases*>(releases);
            self.by_caller += GetCurrentThreadId() == self.caller;
            self.gone++;
         }));
         CHECK(SUCCEEDED(surface.shared->SetPrivateDataInterface(__uuidof(ID3D12Resource), holder.Get())));
         watched++;
      }
   }

   void CheckOnWorker() const
   {
      const ULONGLONG start = GetTickCount64();
      while (gone < watched && GetTickCount64() - start < 10000)
         Sleep(1);
      std::printf("       %d of %d textures released, %d by the game's thread\n", gone.load(), watched, by_caller.load());
      CHECK(watched > 0 && gone == watched && by_caller == 0);
   }
};

// By the one that lets go of them last: the lists that used them, or the client
void TestReleases(Client::State& state, const Scene& scene, const Scene& next)
{
   Owner& owner = *scene.owner;
   Releases by_list;
   CHECK(DrawFrames(state, scene, scene.width, scene.height, false, 2));
   by_list.Watch(state);
   CHECK(DrawFrames(state, next, next.width, next.height, false, 2));
   owner.Finish();
   CHECK(DrawFrames(state, next, next.width, next.height, false, 1)); // The queue lets go of what the GPU is done with
   by_list.CheckOnWorker();

   owner.Finish();
   CHECK(DrawFrames(state, scene, scene.width, scene.height, false, 1));
   owner.Finish();
   Releases by_client;
   by_client.Watch(state);
   Luma::Hooks::Lifetime::D3D12::MoveReferencesToQueue(owner.queue.Get(), 0, nullptr);
   Client::ReleaseTextures(*state.session);
   by_client.CheckOnWorker();
   while (!state.session->IsIdle() && Client::Connected(*state.session))
      Sleep(1);
}

// The helper isn't asked for what it can't take, and a shader that still compiles isn't a refusal. Neither ends the helper, as a draw it can't do does.
void TestRefusals(Client::State& state, Scene& scene)
{
   Client::Session& session = *state.session;
   Owner& owner = *scene.owner;
   const SettingsData settings = GetSettings(scene, 400, 224, true);
   const DrawParams params = GetParams(settings);
   DrawInputs<ID3D12Resource> inputs = scene.GetInputs();
   const auto is_ready = [&] { return Client::GetStatus(session).empty() && Client::IsPrepared(session, state.type) && !session.connection->preparing; };
   const auto prepare = [&](ID3D12GraphicsCommandList* list) { return Client::Prepare(session, list, state.type, settings, params, inputs); };
   const auto draw = [&](ID3D12GraphicsCommandList* list) {
      state.refusal.reset();
      return Client::UpdateSettings(state, list, settings) && Client::Evaluate(state, list, inputs, params);
   };
   CHECK(is_ready() && prepare(owner.list.Get()) == true);

   // A list of the game's own
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;
   CHECK(SUCCEEDED(owner.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
      SUCCEEDED(owner.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))));
   const auto on_other = prepare(list.Get());
   CHECK(!on_other && !on_other.error().can_heal && on_other.error().reason.contains("can't wait"));
   CHECK(!draw(list.Get()) && state.refusal && state.refusal->reason == on_other.error().reason && is_ready());

   D3D12_RESOURCE_DESC desc = scene.color->GetDesc();
   desc.DepthOrArraySize = 2;
   const ComPtr<ID3D12Resource> layers = owner.CreateTexture(desc, READ);
   inputs.source_color = layers.Get();
   const auto of_layers = prepare(owner.list.Get());
   CHECK(!of_layers && !of_layers.error().can_heal && of_layers.error().reason == "\"Color\" has 2 layers and 1 samples" && is_ready());
   CHECK(!draw(owner.list.Get()) && state.refusal && state.refusal->reason == of_layers.error().reason && is_ready());
   inputs.source_color = scene.color.Get();

   const ComPtr<ID3D12Resource> unreadable = owner.CreateTexture(Scene::GetDesc(scene.width, scene.height, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE), D3D12_RESOURCE_STATE_DEPTH_WRITE);
   inputs.depth_buffer = unreadable.Get();
   const auto of_depth = prepare(owner.list.Get());
   CHECK(!of_depth && of_depth.error().reason == "\"Input\" can't be read by shaders" && is_ready());
   inputs.depth_buffer = scene.depth.Get();

   const auto shader = std::exchange(copy_depth, nullptr);
   CHECK(!draw(owner.list.Get()) && !state.refusal && is_ready()); // It still compiles
   copy_depth = shader;
   CHECK(draw(owner.list.Get()) && !state.refusal);

   // The helper leaves at a draw without textures. It's started again, unless all of its last draws failed.
   for (const bool gives_up : {false, true})
   {
      session.attempts = {};
      for (int i = 0; gives_up && i < 4; i++)
         session.attempts.OnFrameFailed();
      session.connection->message->generation = 0;
      CHECK(!draw(owner.list.Get()) && !Client::Connected(session) && state.refusal.has_value() == gives_up);
      CHECK(ReadHelperLog().contains("a draw couldn't be done, it has no provider or no textures"));
      if (gives_up)
      {
         CHECK(!state.refusal->can_heal && state.refusal->reason == Bridge::GAVE_UP);
      }
      session.attempts = {};
      CHECK(WaitUntilReady(session, owner.device.Get()) && Client::Initialize(state, tested) && DrawFrames(state, scene, 400, 224, true, 1));
   }
}

// ---- What a Vulkan game does ----

void TestHelperCreates(Owner& owner)
{
   Bridge::Process helper;
   CHECK(helper.Launch(owner.device->GetAdapterLuid(), nullptr));
   while (!helper.ready && helper.PollStart())
      Sleep(16);
   CHECK(helper.ready);
   if (!helper.ready)
      return;
   Bridge::Message& message = *helper.message;
   const auto is_supported = [&](Type type) { return message.providers[size_t(type)].supported != 0; };
   const auto open = [&]<typename T>(uint64_t& value, ComPtr<T>& object) {
      const Bridge::Handle handle(reinterpret_cast<HANDLE>(uintptr_t(std::exchange(value, 0))));
      return handle.IsValid() && SUCCEEDED(owner.device->OpenSharedHandle(handle.Get(), IID_PPV_ARGS(&object)));
   };
   ComPtr<ID3D12Fence> fence, output_fence;
   CHECK(open(message.fence, fence));
   CHECK(open(message.output_fence, output_fence));
   if (!fence || !output_fence)
      return;

   uint64_t value = 1;
   for (const auto& [width, height] : {std::pair(320u, 180u), std::pair(0u, 0u), std::pair(480u, 270u)})
   {
      if (!width) // A texture D3D12 refuses, it can't be written: the helper says so and lives on
      {
         message.create[0].format = DXGI_FORMAT_BC7_UNORM;
         CHECK(helper.Request(Bridge::Command::Create, 5000) && !message.success);
         message.create[0].format = DXGI_FORMAT_UNKNOWN;
         for (const Type type : {Type::Fsr3, Type::XeSS})
         {
            message.provider = uint32_t(type);
            CHECK(helper.Request(Bridge::Command::Prepare, 5000) && !message.success);
         }
         continue;
      }
      const Scene scene(owner, width, height, 640, 360, width, height, DXGI_FORMAT_R32_FLOAT);
      const DrawInputs<ID3D12Resource> own = scene.GetInputs();
      for (size_t i = 0; i < Bridge::TEXTURES; ++i)
      {
         const D3D12_RESOURCE_DESC desc = (own.*BINDINGS[i].field)->GetDesc();
         message.create[i] = {uint32_t(desc.Width), desc.Height, uint32_t(desc.Format)};
      }
      CHECK(helper.Request(Bridge::Command::Create, 5000) && message.success);
      ComPtr<ID3D12Resource> shared[Bridge::TEXTURES], output;
      for (size_t i = 0; i < Bridge::TEXTURES; ++i)
      {
         CHECK(open(message.textures[i], shared[i]));
         if (!shared[i])
            return;
         if (BINDINGS[i].usage == InputUsage::Output)
         {
            output = shared[i];
            continue;
         }
         ID3D12Resource* const source = own.*BINDINGS[i].field;
         owner.Barrier(source, READ, D3D12_RESOURCE_STATE_COPY_SOURCE);
         owner.Barrier(shared[i].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
         owner.list->CopyResource(shared[i].Get(), source);
         owner.Barrier(source, D3D12_RESOURCE_STATE_COPY_SOURCE, READ);
         owner.Barrier(shared[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
      }
      CHECK(owner.Submit());
      message.settings = {.output_width = 640, .output_height = 360, .render_width = width, .render_height = height, .hdr = 1};
      message.frame = {.width = width, .height = height, .scale_x = float(width), .scale_y = float(height), .fov = 1.f, .near_plane = 0.1f, .far_plane = 1000.f, .exposure = 1.f, .delta = 16.f};
      message.provider = uint32_t(tested);
      message.frame.reset = 1;
      CHECK(helper.Request(Bridge::Command::Prepare, 60000) && message.success); // Without the textures of its frames
      const auto draw = [&](Type type, bool draws) {
         message.provider = uint32_t(type);
         owner.queue->Signal(fence.Get(), value);
         message.input_value = value;
         ++message.frame_index;
         const bool replied = helper.Request(Bridge::Command::Draw, 30000);
         CHECK(replied && (message.success != 0) == draws);
         if (replied) // Otherwise nobody signals it
            owner.queue->Wait(output_fence.Get(), value + 1);
         value += 2;
         return replied;
      };
      for (int i = 0; i < 8; ++i)
      {
         if (!draw(tested, true))
            return;
      }
      // One the card lacks is refused, which leaves the image of the one before, and the helper goes on
      for (const Type type : {Type::Dlss, Type::Fsr4, Type::XeSS})
      {
         if (is_supported(type))
            continue;
         std::printf("       without %s\n", std::string(GetTypeName(type)).c_str());
         if (!draw(type, false))
            return;
      }
      CHECK(scene.GetError(output.Get(), D3D12_RESOURCE_STATE_COMMON, scene.output_height) < 0.05f);
   }
}

// Of the debug layer. With a busy processor, GPU-based validation sometimes reads a state from before the list's barriers, which is the one our textures are
// created in. So a missing barrier from that state isn't found here, only a wrong one is.
bool IsStaleState(std::string_view message)
{
   return message.starts_with("GPU-BASED VALIDATION") && (message.contains("Layout: D3D12_BARRIER_LAYOUT_COMMON(") || message.contains("Layout: D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE("));
}

void CheckMessages(ID3D12InfoQueue* messages)
{
   if (!messages)
      return;
   std::map<int, int> counts;
   for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i)
   {
      SIZE_T size = 0;
      messages->GetMessage(i, nullptr, &size);
      std::vector<std::byte> bytes(size);
      auto* const message = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
      if (FAILED(messages->GetMessage(i, message, &size)) || message->Severity > D3D12_MESSAGE_SEVERITY_ERROR || IsStaleState(message->pDescription))
         continue;
      if (counts[int(message->ID)]++ == 0)
         std::printf("       D3D12: %s\n", message->pDescription);
   }
   messages->ClearStoredMessages();
   CHECK(counts.empty());
}
} // namespace

int main(int argc, char**)
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   ComPtr<IDXGIFactory4> factory;
   ComPtr<IDXGIAdapter> adapter;
   if (const ComPtr<IDXGIAdapter1> card = FindCard())
      adapter = card;
   else
   {
      tested = Type::XeSS;
      if (failures || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))))
         return 1;
   }
   ComPtr<ID3D12Debug> debug;
   if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
   {
      debug->EnableDebugLayer();
      // Only GPU-based validation checks the state in which a shader reads a texture.
      if (ComPtr<ID3D12Debug1> on_gpu; SUCCEEDED(debug.As(&on_gpu)))
         on_gpu->SetEnableGPUBasedValidation(TRUE);
   }
   Owner owner;
   if (!owner.Init(adapter.Get()))
      return 1;
   if (argc > 1) // TestDeadGame's
   {
      const auto session = Client::CreateSession(owner.device.Get());
      Sleep(30000);
      return 0;
   }
   ComPtr<ID3D12InfoQueue> messages;
   owner.device.As(&messages);
   std::printf("The debug layer: %s\n", messages ? "yes" : "no");

   ComPtr<ID3DBlob> blob;
   if (FAILED(D3DCompile(COPY_DEPTH, sizeof(COPY_DEPTH) - 1, nullptr, nullptr, nullptr, "main", "cs_5_1", 0, 0, &blob, nullptr)))
      return 1;
   copy_depth = std::make_shared<Luma::Shaders::CompiledShader>();
   const auto* const bytes = static_cast<const uint8_t*>(blob->GetBufferPointer());
   copy_depth->bytecode.assign(bytes, bytes + blob->GetBufferSize());

   std::printf("Start\n");
   Client::State state;
   state.session = Client::CreateSession(owner.device.Get());
   CHECK(!Client::Initialize(state, tested)); // Still starting
   CHECK(WaitUntilReady(*state.session, owner.device.Get()) && Client::Initialize(state, tested));
   if (!Client::Connected(*state.session))
      return failures;

   std::printf("Upscaling, every input\n");
   Scene scene(owner, 320, 180, 640, 360, 320, 180);
   CHECK(DrawFrames(state, scene, 320, 180, false, 8));
   CHECK(scene.GetError() < 0.05f);
   CheckDepth(state, owner, 320, 180);
   CHECK(Client::GetJitterPhases(state) == 32); // 8 * 2^2

   std::printf("The first frame after a resize, with the last ones on the GPU\n");
   {
      const Scene next(owner, 480, 270, 480, 270, 480, 270, DXGI_FORMAT_R32_TYPELESS);
      CHECK(DrawFrames(state, scene, 320, 180, false, 8) && DrawFrames(state, next, 480, 270, false, 1));
      CHECK(next.GetError() < 0.05f);
      CheckDepth(state, owner, 480, 270);
   }

   std::printf("The textures that aren't used any more\n");
   TestReleases(state, scene, Scene(owner, 480, 270, 480, 270, 480, 270, DXGI_FORMAT_R32_TYPELESS));
   CheckMessages(messages.Get());

   std::printf("The depth is a mask too\n");
   {
      Scene masked(owner, 320, 180, 640, 360, 320, 180, DXGI_FORMAT_R32_TYPELESS);
      masked.mask = masked.depth;
      CHECK(DrawFrames(state, masked, 320, 180, false, 8));
      CHECK(masked.GetError() < 0.05f);
      CheckDepth(state, owner, 320, 180);
      CheckMessages(messages.Get());
   }

   std::printf("Two queues\n");
   Owner other; // Of the same device, and its images have another gradient
   CHECK(other.Init(adapter.Get()) && other.device == owner.device);
   {
      const Scene on_other(other, 320, 180, 640, 360, 160, 180);
      CHECK(DrawFrames(state, scene, 320, 180, false, 8) && DrawFrames(state, on_other, 320, 180, false, 8));
      other.Finish();
      CHECK(scene.GetError() < 0.05f); // Its last list, which copies the output, wasn't executed before
      CHECK(on_other.GetError() > 0.1f);
      CHECK(DrawFrames(state, scene, 320, 180, false, 8));
      CHECK(scene.GetError() < 0.05f);
      CheckMessages(messages.Get());
   }

   for (const Type type : {Type::Dlss, Type::Fsr4, Type::XeSS})
   {
      if (type == tested || !Client::Initialize(state, type))
         continue;
      std::printf("%s\n", std::string(GetTypeName(type)).c_str());
      const Scene large(owner, 960, 540, 1920, 1080, 960, 540, DXGI_FORMAT_R32_FLOAT);
      CHECK(DrawFrames(state, large, 960, 540, false, 8));
      // NVIDIA's development DLL writes a text over the last quarter
      CHECK(large.GetError(large.output.Get(), WRITE, type == Type::Dlss ? 810 : 1080) < 0.1f);
      CheckDepth(state, owner, 960, 540);
   }
   CHECK(Client::Initialize(state, tested));
   CheckMessages(messages.Get());

   std::printf("Dynamic resolution\n");
   scene = Scene(owner, 640, 360, 640, 360, 400, 224);
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);
   CheckDepth(state, owner, 400, 224);

   std::printf("Refusals\n");
   TestRefusals(state, scene);

   std::printf("Nothing of it selected\n");
   CheckRelease(*state.session, tested);
   CheckReleaseAfterRefusal(*state.session, [&](Type type) {
      SettingsData settings = GetSettings(scene, 400, 224, true);
      settings.output_width = 200;
      settings.output_height = 112;
      return Client::Prepare(*state.session, owner.list.Get(), type, settings, GetParams(settings), scene.GetInputs());
   });
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);

   std::printf("Lost helper\n");
   TerminateProcess(state.session->connection->process.Get(), 1);
   CHECK(WaitForSingleObject(state.session->connection->process.Get(), 30'000) == WAIT_OBJECT_0);
   CHECK(!Client::Connected(*state.session) && !DrawFrames(state, scene, 400, 224, true, 1));
   owner.Finish(); // No wait of the GPU is left behind
   CHECK(WaitUntilReady(*state.session, owner.device.Get()) && Client::Initialize(state, tested));
   {
      // The new helper's first draw fails and the next one is on another queue, which must not wait for a draw that never ran
      const Scene on_other(other, 640, 360, 640, 360, 400, 224);
      const auto shader = std::exchange(copy_depth, nullptr);
      CHECK(!DrawFrames(state, on_other, 400, 224, true, 1) && Client::Connected(*state.session));
      copy_depth = shader;
   }
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   CHECK(scene.GetError() < 0.05f);

   std::printf("Shutdown, with the last frames on the GPU\n");
   CHECK(DrawFrames(state, scene, 400, 224, true, 8));
   Client::ReleaseResources(state);
   owner.Finish();
   CHECK(IsHelperGone());
   while (Luma::System::UpscalerProcess::IsEnding(Bridge::CALLER))
      Sleep(1);
   CHECK(SUCCEEDED(owner.device->GetDeviceRemovedReason()));
   CheckMessages(messages.Get());

   std::printf("Dead game\n");
   TestDeadGame();

   std::printf("The helper creates\n");
   TestHelperCreates(owner);
   owner.Finish();
   CHECK(IsHelperGone());
   const std::string log = ReadHelperLog();
   CHECK(log.contains("FSR 3 doesn't run, its inputs couldn't be made"));
   CHECK(log.contains("XeSS doesn't run, its inputs couldn't be made")); // The same reason, of another provider
   CheckMessages(messages.Get());

   if (failures)
      std::printf("%d failed\n", failures);
   else
      std::printf("All passed\n");
   return failures;
}
