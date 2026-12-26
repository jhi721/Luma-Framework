#include "FrameGeneration.hpp"

#include <algorithm>
#include <cfloat>
#include <cstring>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <filesystem>
#include <span>
#include <string_view>
#include <utility>
#include <vector>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>

#include <DirectXMath.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_helpers_dlssg_d3d.h>

#include "Effects/FrameGeneration/D3D12/D3D12FfxFg.hpp"
#include "Effects/FrameGeneration/FGBridgeProtocol.hpp"
#include "Effects/SuperResolution/DlssCommon.hpp"
#include "Log/Log.hpp"
#include "Log/LogFile.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

namespace {
using namespace Luma::Effects::FG;
using namespace Luma::Effects::FG::Bridge;
using Microsoft::WRL::ComPtr;
namespace Log = Luma::Log;
namespace Paths = Luma::System::Paths;
namespace DlssCommon = Luma::Effects::SR::DlssCommon;
namespace Wrappers = Microsoft::WRL::Wrappers;
using Handle = Wrappers::HandleT<Wrappers::HandleTraits::HANDLETraits>;

// All on a compute queue: on an AMD iGPU the direct one stalled behind the game's own work for up to a second, on NVIDIA they cost the same
constexpr D3D12_COMMAND_LIST_TYPE QUEUE_TYPE = D3D12_COMMAND_LIST_TYPE_COMPUTE;
constexpr D3D12_RESOURCE_STATES READ_STATE = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; // The only read state it has

struct Gpu
{
   static constexpr uint32_t LISTS = 4;

   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandQueue> queue;
   ComPtr<ID3D12Fence> fence;
   ComPtr<ID3D12CommandAllocator> allocators[LISTS];
   ComPtr<ID3D12GraphicsCommandList> list;
   uint64_t value = 0;

   bool Init(const LUID& luid)
   {
      const D3D12_COMMAND_QUEUE_DESC queue_desc = {.Type = QUEUE_TYPE, .Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH};
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter1> adapter;
      if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) ||
         FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))) ||
         FAILED(device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue))) || FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
         return false;
      for (ComPtr<ID3D12CommandAllocator>& allocator : allocators)
         if (FAILED(device->CreateCommandAllocator(QUEUE_TYPE, IID_PPV_ARGS(&allocator))))
            return false;
      return SUCCEEDED(device->CreateCommandList(0, QUEUE_TYPE, allocators[0].Get(), nullptr, IID_PPV_ARGS(&list))) && SUCCEEDED(list->Close());
   }

   void Wait(uint64_t wanted) const
   {
      if (fence->GetCompletedValue() < wanted)
         fence->SetEventOnCompletion(wanted, nullptr); // Returns once it's reached
   }

   ID3D12GraphicsCommandList* Open()
   {
      Wait(value + 1 - std::min(value + 1, uint64_t(LISTS)));
      ID3D12CommandAllocator* const allocator = allocators[value % LISTS].Get();
      return SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator, nullptr)) ? list.Get() : nullptr;
   }

   bool Execute()
   {
      if (FAILED(list->Close()))
         return false;
      ID3D12CommandList* const lists[] = {list.Get()};
      queue->ExecuteCommandLists(1, lists);
      return SUCCEEDED(queue->Signal(fence.Get(), ++value));
   }
};

using SlotTextures = ComPtr<ID3D12Resource>[TEXTURE_COUNT];

struct Fsr
{
   D3D12::FfxFg::State state;

   bool Create(const Gpu& gpu, Message& message)
   {
      const auto capabilities = D3D12::FfxFg::Load(state, gpu.device.Get());
      if (!capabilities)
      {
         Log::Error("FSR FG isn't available");
         return false;
      }
      state.desc = {.Width = message.width, .Height = message.height, .Format = DXGI_FORMAT(message.format)};
      state.prepare_fence = gpu.fence;
      message.max_generated = 1;
      strncpy_s(message.version_name, capabilities->version.c_str(), _TRUNCATE);
      return true;
   }

   bool Generate(const Gpu& gpu, const Message& message, const FrameMessage& frame, const SlotTextures& textures)
   {
      state.prepare_fence_value = gpu.value;
      const D3D12::FrameInputs inputs = {
         .command_list = gpu.list.Get(),
         .constants = frame.constants,
         .depth = textures[DEPTH].Get(),
         .motion_vectors = textures[MOTION_VECTORS].Get(),
         .hudless = frame.has_hudless ? textures[HUDLESS].Get() : nullptr,
         .states = {.depth = READ_STATE, .motion_vectors = READ_STATE, .hudless = READ_STATE},
         .hdr = message.hdr != 0,
      };
      return D3D12::FfxFg::Generate(state, {.inputs = inputs, .frame = textures[FRAME].Get(), .output = textures[GENERATED].Get(), .frame_id = frame.n, .max_nits = frame.max_nits, .debug_view = frame.debug_view});
   }
};

// NGX itself, as Streamline only works with a swapchain
struct Dlss
{
   NVSDK_NGX_Parameter* parameters = nullptr;
   NVSDK_NGX_Handle* feature = nullptr;

   bool Create(Gpu& gpu, Message& message)
   {
      const std::filesystem::path directory = Paths::GetRuntimeDirectory(L"Streamline", L"nvngx_dlssg.dll", L"Streamline");
      const std::filesystem::path data_directory = Luma::System::Modules::GetSelfDirectory();
      const wchar_t* const feature_paths[] = {directory.c_str()};
      NVSDK_NGX_FeatureCommonInfo info = {.PathListInfo = {feature_paths, 1}};
      info.LoggingInfo.LoggingCallback = [](const char* text, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature) {
         std::string_view line = text;
         while (line.ends_with('\n') || line.ends_with('\r'))
            line.remove_suffix(1);
         Log::Info("NGX: {}", line);
      };
#if DEVELOPMENT
      info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
#endif
      info.LoggingInfo.DisableOtherLoggingSinks = true;
      NVSDK_NGX_Result result = NVSDK_NGX_D3D12_Init_with_ProjectID(DlssCommon::PROJECT_ID, NVSDK_NGX_ENGINE_TYPE_CUSTOM, DlssCommon::ENGINE_VERSION, data_directory.c_str(), gpu.device.Get(), &info);
      if (NVSDK_NGX_FAILED(result))
      {
         Log::Error("NGX didn't start (0x{:08X})", uint32_t(result));
         return false;
      }
      result = NVSDK_NGX_D3D12_GetCapabilityParameters(&parameters);
      if (NVSDK_NGX_FAILED(result))
      {
         Log::Error("NGX has no capabilities (0x{:08X})", uint32_t(result));
         return false;
      }
      int available = 0;
      int init_result = 0;
      message.max_generated = 1;
      parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available);
      parameters->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &init_result);
      parameters->Get(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax, &message.max_generated);
      if (!available)
      {
         Log::Error("DLSS frame generation isn't available (0x{:08X}): it needs an RTX 40 or newer, and hardware accelerated GPU scheduling on in Windows", uint32_t(init_result));
         return false;
      }
      NVSDK_NGX_DLSSG_Create_Params desc = {
         .Width = message.width,
         .Height = message.height,
         .NativeBackbufferFormat = message.format,
         .RenderWidth = message.input_width,
         .RenderHeight = message.input_height,
         .DynamicResolutionScaling = true, // The game can draw into a part of the textures
      };
      // Like Streamline's provider: the images without the UI are interpolated, and the UI goes over them
      NVSDK_NGX_Parameter_SetUI(parameters, NVSDK_NGX_DLSSG_Parameter_UserInterfaceRecompositionEnabled, message.ui_format != 0);
      ID3D12GraphicsCommandList* const list = gpu.Open();
      if (!list)
         return false;
      result = NGX_D3D12_CREATE_DLSSG(list, 1, 1, &feature, parameters, &desc);
      if (!gpu.Execute())
         return false;
      gpu.Wait(gpu.value);
      if (NVSDK_NGX_FAILED(result))
      {
         Log::Error("DLSS refused to create the frame generation (0x{:08X})", uint32_t(result));
         return false;
      }
      strncpy_s(message.version_name, "NGX DLSS-G", _TRUNCATE);
      return true;
   }

   bool Generate(const Gpu& gpu, const Message& message, const FrameMessage& frame, const SlotTextures& textures)
   {
      using namespace DirectX;
      const FrameConstants& constants = frame.constants;
      const auto load = [](const float (&source)[16]) {
         return XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(&source));
      };
      const auto store = [](float (&target)[4][4], FXMMATRIX matrix) {
         XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(&target), matrix);
      };
      const auto store_vector = [](float (&target)[3], FXMVECTOR vector) {
         XMStoreFloat3(reinterpret_cast<XMFLOAT3*>(&target), vector);
      };
      const XMMATRIX view_to_clip = load(constants.view_to_clip);
      const XMMATRIX view_to_world = XMMatrixInverse(nullptr, load(constants.world_to_view));

      NVSDK_NGX_DLSSG_Opt_Eval_Params options = {};
      store(options.cameraViewToClip, view_to_clip);
      store(options.clipToCameraView, XMMatrixInverse(nullptr, view_to_clip));
      store(options.clipToLensClip, XMMatrixIdentity());
      store(options.clipToPrevClip, load(constants.clip_to_prev_clip));
      store(options.prevClipToClip, load(constants.prev_clip_to_clip));
      options.multiFrameCount = message.generated_frames;
      options.jitterOffset[0] = constants.jitter_x;
      options.jitterOffset[1] = constants.jitter_y;
      // To pixels of the render resolution. Streamline takes a scale to UV and makes this one from it.
      options.mvecScale[0] = constants.mvs_scale.x;
      options.mvecScale[1] = constants.mvs_scale.y;
      store_vector(options.cameraRight, XMVector3Normalize(view_to_world.r[0]));
      store_vector(options.cameraUp, XMVector3Normalize(view_to_world.r[1]));
      store_vector(options.cameraFwd, XMVector3Normalize(view_to_world.r[2]));
      store_vector(options.cameraPos, view_to_world.r[3]);
      options.cameraNear = constants.near_plane;
      options.cameraFar = constants.far_plane;
      options.cameraFOV = constants.vert_fov > 0.f ? constants.vert_fov : 1.0472f;
      options.cameraAspectRatio = float(constants.render_size.x) / float(constants.render_size.y);
      options.colorBuffersHDR = message.hdr != 0;
      options.depthInverted = constants.inverted_depth;
      options.cameraMotionIncluded = true;
      // Streamline's default, so all vectors are valid. The struct's 0 would drop the vectors of everything that stands still.
      options.motionVectorsInvalidValue = FLT_MAX;
      options.reset = constants.reset;
      options.mvecsSubrectSize = options.depthSubrectSize = {constants.render_size.x, constants.render_size.y};

      NVSDK_NGX_D3D12_DLSSG_Eval_Params resources = {
         .pBackbuffer = textures[FRAME].Get(),
         .pDepth = textures[DEPTH].Get(),
         .pMVecs = textures[MOTION_VECTORS].Get(),
         .pHudless = frame.has_hudless ? textures[HUDLESS].Get() : nullptr,
         .pUI = frame.has_ui ? textures[UI].Get() : nullptr,
      };
      NVSDK_NGX_Parameter_SetULL(parameters, NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID, frame.n);
      for (uint32_t i = 0; i < message.generated_frames; i++)
      {
         options.multiFrameIndex = i + 1;
         resources.pOutputInterpFrame = textures[GENERATED + i].Get();
         if (const NVSDK_NGX_Result result = NGX_D3D12_EVALUATE_DLSSG(gpu.list.Get(), feature, parameters, &resources, &options); NVSDK_NGX_FAILED(result))
         {
            Log::Error("DLSS refused frame {}, generated {} of {} (0x{:08X})", frame.n, i + 1, message.generated_frames, uint32_t(result));
            return false;
         }
      }
      return true;
   }
};

// An x64 ReShade the player put next to DLSS-G's dll, for add-ons that change DLSS (e.g. to unlock more generated frames). It isn't next to
// the exe, as the game's own 32-bit ReShade and its configuration are there. Before the device is created, as ReShade loads its add-ons then.
void LoadReShade()
{
   const std::filesystem::path directory = Paths::GetRuntimeDirectory(L"Streamline", L"nvngx_dlssg.dll", L"Streamline");
   std::error_code error;
   if (!std::filesystem::exists(directory / L"ReShade64.dll", error))
      return;
   SetEnvironmentVariableW(L"RESHADE_BASE_PATH_OVERRIDE", directory.c_str());
   if (LoadLibraryW((directory / L"ReShade64.dll").c_str()))
      Log::Info("Loaded ReShade64.dll from DLSS-G's directory");
   else
      Log::Warning("ReShade64.dll in DLSS-G's directory didn't load (error {})", GetLastError());
}

// For a game that has no D3D device: the textures and the fences, and their handles in its process
bool CreateShared(const Gpu& gpu, HANDLE parent, Message& message, std::span<SlotTextures, SLOTS> textures, ComPtr<ID3D12Fence>& fence_in, ComPtr<ID3D12Fence>& fence_out)
{
   const auto give = [&](ID3D12DeviceChild* object, uint64_t& given) {
      HANDLE shared = nullptr, result = nullptr;
      if (FAILED(gpu.device->CreateSharedHandle(object, nullptr, GENERIC_ALL, nullptr, &shared)))
         return false;
      const bool moved = DuplicateHandle(GetCurrentProcess(), shared, parent, &result, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE);
      given = uintptr_t(result);
      return moved;
   };
   const auto create_texture = [&](uint32_t index, ComPtr<ID3D12Resource>& texture) {
      constexpr D3D12_HEAP_PROPERTIES HEAP = {.Type = D3D12_HEAP_TYPE_DEFAULT};
      D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = message.width, .Height = message.height, .DepthOrArraySize = 1, .MipLevels = 1, .Format = DXGI_FORMAT(message.format), .SampleDesc = {.Count = 1}, .Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
      if (index == DEPTH)
      {
         desc.Width = message.input_width;
         desc.Height = message.input_height;
         desc.Format = DXGI_FORMAT(message.depth_format);
      }
      else if (index == MOTION_VECTORS)
      {
         desc.Width = message.motion_vectors_width;
         desc.Height = message.motion_vectors_height;
         desc.Format = DXGI_FORMAT(message.motion_vectors_format);
      }
      else if (index == UI)
         desc.Format = DXGI_FORMAT(message.ui_format);
      const HRESULT result = gpu.device->CreateCommittedResource(&HEAP, D3D12_HEAP_FLAG_SHARED, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&texture));
      if (FAILED(result))
         Log::Error("D3D12 refused a shared {}x{} texture (format {}, 0x{:08X})", desc.Width, desc.Height, int(desc.Format), uint32_t(result));
      return SUCCEEDED(result);
   };
   for (uint32_t slot = 0; slot < SLOTS; slot++)
      for (uint32_t i = 0; i < TEXTURE_COUNT; i++)
         if (IsUsed(message, i) && (!create_texture(i, textures[slot][i]) || !give(textures[slot][i].Get(), message.textures[slot][i])))
            return false;
   return SUCCEEDED(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_in))) && give(fence_in.Get(), message.fence_in) &&
      SUCCEEDED(gpu.device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_out))) && give(fence_out.Get(), message.fence_out);
}

// The oldest frame after `last`. One the game is still writing is newer than all that are ready.
const FrameMessage* FindNextFrame(const Message& message, uint64_t last)
{
   const FrameMessage* next = nullptr;
   for (const FrameMessage& frame : message.slots)
      if (frame.n > last && (!next || frame.n < next->n))
         next = &frame;
   return next;
}

int Generate(HANDLE parent, Message& message)
{
   const auto fail = [&](std::string_view reason) {
      Log::Error("{}", reason);
      message.state.store(HelperState::Failed, std::memory_order_release);
      return 1;
   };
   const auto duplicate = [parent](uint64_t value) {
      HANDLE result = nullptr;
      DuplicateHandle(parent, reinterpret_cast<HANDLE>(value), GetCurrentProcess(), &result, 0, FALSE, DUPLICATE_SAME_ACCESS);
      return Handle(result);
   };
   if (message.generated_frames == 0 || message.generated_frames > MAX_GENERATED || (message.type != Type::DlssG && message.type != Type::FsrFg))
      return fail("The game asked for something unknown");
   const bool is_dlss = message.type == Type::DlssG;
   if (is_dlss)
      LoadReShade();
   Gpu gpu;
   if (!gpu.Init({message.luid_low, message.luid_high}))
      return fail("No D3D12 device on the game's GPU");

   const auto open = [&]<typename T>(uint64_t value, ComPtr<T>& target) {
      const Handle handle = duplicate(value);
      return handle.IsValid() && SUCCEEDED(gpu.device->OpenSharedHandle(handle.Get(), IID_PPV_ARGS(&target)));
   };
   SlotTextures textures[SLOTS];
   ComPtr<ID3D12Fence> fence_in, fence_out;
   const Handle frames = duplicate(message.frames);
   const bool creates = message.fence_in == 0;
   bool opened = frames.IsValid() && (creates || (open(message.fence_in, fence_in) && open(message.fence_out, fence_out)));
   for (uint32_t slot = 0; slot < SLOTS && !creates; slot++)
      for (uint32_t i = 0; i < TEXTURE_COUNT; i++)
         opened = opened && (!IsUsed(message, i) || open(message.textures[slot][i], textures[slot][i]));
   if (!opened)
      return fail("The shared textures didn't open");

   Fsr fsr;
   Dlss dlss;
   if (!(is_dlss ? dlss.Create(gpu, message) : fsr.Create(gpu, message)))
      return fail("Frame generation didn't start");
   if (creates && !CreateShared(gpu, parent, message, textures, fence_in, fence_out))
      return fail("The shared textures weren't made");
   Log::Info("Ready: {}, {}x{}, format {}, {}, {} generated per rendered frame (up to {})", message.version_name, message.width, message.height, message.format, message.hdr ? "HDR" : "SDR", message.generated_frames, message.max_generated);
   message.state.store(HelperState::Ready, std::memory_order_release);

   uint64_t last = 0;
   uint64_t count = 0;
   const HANDLE handles[] = {parent, frames.Get()};
   while (WaitForMultipleObjects(2, handles, FALSE, INFINITE) == WAIT_OBJECT_0 + 1 && !message.stop)
   {
      const FrameMessage* const next = FindNextFrame(message, last);
      if (!next)
         continue;
      const FrameMessage frame = *next;
      last = frame.n;
      const SlotTextures& slot = textures[frame.n % SLOTS];
      std::vector<D3D12_RESOURCE_BARRIER> barriers;
      for (uint32_t i = 0; i < TEXTURE_COUNT; i++)
         if (IsUsed(message, i))
            barriers.push_back({.Transition = {slot[i].Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, i < GENERATED || i == UI ? READ_STATE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS}});
      ID3D12GraphicsCommandList* const list = gpu.Open();
      bool generated = list != nullptr;
      if (generated)
      {
         gpu.queue->Wait(fence_in.Get(), frame.n);
         list->ResourceBarrier(UINT(barriers.size()), barriers.data());
         generated = is_dlss ? dlss.Generate(gpu, message, frame, slot) : fsr.Generate(gpu, message, frame, slot);
         for (D3D12_RESOURCE_BARRIER& barrier : barriers)
            std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
         list->ResourceBarrier(UINT(barriers.size()), barriers.data());
         generated = gpu.Execute() && generated;
      }
      gpu.queue->Signal(fence_out.Get(), generated ? frame.n : UINT64_MAX);
      if (!generated)
      {
         Log::Error("Frame {} failed, after {} generated ones", frame.n, count);
         gpu.Wait(gpu.value);
         return 1;
      }
      count++;
   }
   Log::Info("Asked to end after {} frames", count);
   gpu.Wait(gpu.value);
   Log::Info("The GPU has no work of it left");
   return 0;
}
} // namespace

int RunFrameGeneration(HANDLE parent, HANDLE mapping)
{
   Paths::Initialize();
   Log::Open(Luma::System::Modules::GetSelfDirectory() / LOG_NAME); // Beside one that's still ending: "Luma-FrameGeneration.2.log"
   Log::Info("Process {}", GetCurrentProcessId());
   // Only what keeps its place in every version, until the versions are known to match
   auto* message = static_cast<Message*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, offsetof(Message, max_generated)));
   if (!message)
      return 1;
   message->helper_version = VERSION;
   int result = 1;
   if (message->version != VERSION)
   {
      Log::Error("The game's Luma has frame generation protocol {}, this Luma-Upscaler.exe has {}: install both from the same archive", message->version, VERSION);
      message->state.store(HelperState::WrongVersion, std::memory_order_release);
   }
   else
   {
      UnmapViewOfFile(message);
      message = static_cast<Message*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Message)));
      if (!message)
         return 1;
      result = Generate(parent, *message);
   }
   UnmapViewOfFile(message);
   Log::Close();
   return result;
}
