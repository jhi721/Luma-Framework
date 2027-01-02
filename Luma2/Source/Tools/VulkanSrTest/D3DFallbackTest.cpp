// Luma's super resolution on D3D11 and D3D12 with fakes of the providers, which refuse or fail as the test tells them: who draws the game's frame then. On
// WARP, so it needs no card nor GPU lock. Built once more with LUMA_USE_SR_BRIDGE, where the providers but Luma TAA are a fake of the 64 bit helper's.
// Exit code: the failures.

#include <algorithm>
#include <array>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <wrl/client.h>

#include "DeviceData/DeviceData.hpp"
#include "Display/D3D11/D3D12Interop.hpp"
#include "Draw/D3D11/D3D11Draw.hpp"
#include "Effects/FrameGeneration/FrameGenerationModule.hpp"
#include "Effects/SuperResolution/D3D11/D3D11Providers.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Effects/SuperResolution/D3D12/D3D12Dlss.hpp"
#include "Effects/SuperResolution/D3D12/D3D12FfxFsr.hpp"
#include "Effects/SuperResolution/D3D12/D3D12LumaTaa.hpp"
#include "Effects/SuperResolution/D3D12/D3D12SRBridge.hpp"
#include "Effects/SuperResolution/D3D12/D3D12SuperResolution.hpp"
#include "Effects/SuperResolution/D3D12/D3D12XeSS.hpp"
#include "Effects/SuperResolution/SuperResolutionKeys.hpp"
#include "Game/GameRegistry.hpp"
#include "Hooks/D3D12/D3D12Lifetime.hpp"
#include "Hooks/ObjectLifetime.hpp"
#include "Log/Log.hpp"
#include "Resources/D3D11/D3D11ResourceAllocator.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Resources/D3D12/D3D12ResourceAllocator.hpp"
#include "Resources/D3D12/D3D12ResourceDatabase.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourcePool.hpp"
#include "Resources/SamplerMirrors.hpp"
#include "Settings/Settings.hpp"
#include "System/Modules.hpp"

using namespace Luma;
namespace SR = Effects::SR;
namespace DB = Resources::Database;
using Microsoft::WRL::ComPtr;
using SR::Provider;
using SR::Type;

namespace {
constexpr Math::uint2 IMAGE_SIZE = {64, 64};
constexpr auto& BINDINGS = SR::INPUT_BINDINGS<ID3D11Resource>;

enum class Answer
{
   Draws,
   Unavailable, // From the start
   NotMade, // It can't take what the game draws
   Fails, // An error that may heal
   NotReady,
   Lost, // The helper ends with the draw
};

struct Fake
{
   Answer answer = Answer::Draws;
   int asked = 0, drawn = 0, released = 0;
   bool has_mask = false; // At its last draw
};

std::array<Fake, SR::TYPE_COUNT> fakes;
Provider choice = Provider::Auto;
int32_t dlss_preset = 0;
bool has_stand_in = true;
int prepared_pipelines = 0, retired_releases = 0; // Presents that did, on D3D12
SR::SettingsData prepared_settings; // Of the last pipeline
std::array<ComPtr<ID3D11Resource>, BINDINGS.size()> textures_11;
std::array<ComPtr<ID3D12Resource>, BINDINGS.size()> textures_12;
ComPtr<ID3D11Texture2D> stand_in_11;
ComPtr<ID3D12Resource> stand_in_12;
std::vector<std::string> errors; // Luma's log
int failures = 0;

Fake& Get(Type type)
{
   return fakes[size_t(type)];
}

void Check(bool passed, std::string_view name)
{
   std::printf("  %s %.*s\n", passed ? "ok  " : "FAIL", int(name.size()), name.data());
   failures += passed ? 0 : 1;
}

template <typename State>
bool Init(State& state, Type type)
{
   state.capabilities = {.initialized = true, .supported = Get(type).answer != Answer::Unavailable};
   return state.capabilities.supported;
}

template <typename State>
bool Update(State& state, Type type)
{
   Get(type).asked++;
   if (Get(type).answer == Answer::NotMade)
   {
      state.refusal = {"it made no context"};
   }
   return Get(type).answer != Answer::NotMade;
}

template <typename State>
bool Evaluate(State& state, Type type)
{
   if (Get(type).answer == Answer::Fails)
   {
      state.refusal = {"its execution failed", true};
   }
   Get(type).drawn += Get(type).answer == Answer::Draws;
   return Get(type).answer == Answer::Draws;
}
} // namespace

// ---- The providers ----

#define FAKE_PROVIDER(Name, Context, Input, type)                                                           \
   void Name::Deinit(State& state) { state.capabilities = {}; }                                             \
   void Name::ReleaseResources([[maybe_unused]] State& state) { ::Get(type).released++; }                   \
   bool Name::UpdateSettings(State& state, Context*, const SettingsData&) { return ::Update(state, type); } \
   bool Name::Evaluate(State& state, Context*, const DrawInputs<Input>& inputs, const DrawParams&)          \
   {                                                                                                        \
      ::Get(type).has_mask = inputs.bias_mask != nullptr;                                                   \
      return ::Evaluate(state, type);                                                                       \
   }                                                                                                        \
   int Name::GetJitterPhases(const State&) { return 8; }

namespace Luma::Effects::SR::D3D11 {
FAKE_PROVIDER(LumaTaa, ID3D11DeviceContext, ID3D11Resource, Type::LumaTaa)

bool LumaTaa::Init(State& state, ID3D11Device*) { return ::Init(state, Type::LumaTaa); }
#if !defined(LUMA_USE_SR_BRIDGE)
FAKE_PROVIDER(Dlss, ID3D11DeviceContext, ID3D11Resource, Type::Dlss)
FAKE_PROVIDER(Fsr3, ID3D11DeviceContext, ID3D11Resource, Type::Fsr3)
FAKE_PROVIDER(Fsr4, ID3D11DeviceContext, ID3D11Resource, Type::Fsr4)
FAKE_PROVIDER(XeSS, ID3D11DeviceContext, ID3D11Resource, Type::XeSS)

bool Dlss::Init(State& state, ID3D11Device*) { return ::Init(state, Type::Dlss); }

bool Fsr3::Init(State& state, ID3D11Device*) { return ::Init(state, Type::Fsr3); }

bool Fsr4::Init(State& state, ID3D11Device*, Display::D3D11::D3D12Interop::Context*) { return ::Init(state, Type::Fsr4); }

bool XeSS::Init(State& state, ID3D11Device*, Display::D3D11::D3D12Interop::Context*) { return ::Init(state, Type::XeSS); }
#endif
} // namespace Luma::Effects::SR::D3D11

namespace Luma::Effects::SR::D3D12 {
FAKE_PROVIDER(LumaTaa, ID3D12GraphicsCommandList, ID3D12Resource, Type::LumaTaa)

bool LumaTaa::Init(State& state, ID3D12Device*) { return ::Init(state, Type::LumaTaa); }

void LumaTaa::PreparePipeline(State&, const SettingsData& settings)
{
   prepared_pipelines++;
   prepared_settings = settings;
}
} // namespace Luma::Effects::SR::D3D12

#if !defined(LUMA_USE_SR_BRIDGE)
namespace Luma::Effects::SR::D3D12 {
FAKE_PROVIDER(Dlss, ID3D12GraphicsCommandList, ID3D12Resource, Type::Dlss)
FAKE_PROVIDER(FfxFsr, ID3D12GraphicsCommandList, ID3D12Resource, (state.want_fsr4 ? Type::Fsr4 : Type::Fsr3))
FAKE_PROVIDER(XeSS, ID3D12GraphicsCommandList, ID3D12Resource, Type::XeSS)

bool Dlss::Init(State& state, ID3D12Device*) { return ::Init(state, Type::Dlss); }

uint32_t Dlss::ReleaseRetired(State&)
{
   retired_releases++;
   return 0;
}

bool XeSS::Init(State& state, ID3D12Device*) { return ::Init(state, Type::XeSS); }

bool FfxFsr::Init(State& state, ID3D12Device*, bool want_fsr4)
{
   state.want_fsr4 = want_fsr4;
   return ::Init(state, want_fsr4 ? Type::Fsr4 : Type::Fsr3);
}
} // namespace Luma::Effects::SR::D3D12
#else
// ---- The helper ----

namespace {
int prepare_calls = 3; // Until one is done

struct FakeSession
{
   bool is_connected = false;
   int starts_in = 0, prepares_in = 0; // Presents, and its calls
   int prepares = 0;
   bool has_memory = false;
   Type prepared = Type::None, preparing = Type::None;

   bool Reconnect()
   {
      if (!is_connected && --starts_in <= 0)
      {
         is_connected = true;
      }
      return is_connected;
   }

   std::expected<bool, SR::Refusal> Prepare(Type type)
   {
      if (!is_connected)
         return false;
      if (prepared == type)
         return true;
      prepared = Type::None;
      if (std::exchange(preparing, type) != type)
      {
         prepares++;
         prepares_in = prepare_calls;
         has_memory = true;
      }
      if (--prepares_in > 0)
         return false;
      preparing = Type::None;
      if (Get(type).answer == Answer::NotMade)
         return std::unexpected(SR::Refusal{"the helper couldn't prepare it", true});
      prepared = type;
      return true;
   }

   // As the clients': once, and not while it prepares
   bool Release()
   {
      if (!has_memory || (preparing != Type::None && --prepares_in > 0))
         return false;
      preparing = prepared = Type::None;
      return std::exchange(has_memory, false);
   }
};

FakeSession* helper = nullptr;
int sessions = 0, releases = 0;

bool HasHelperStream(ID3D11DeviceContext*) { return true; }

bool HasHelperStream(ID3D12GraphicsCommandList* list) { return Hooks::Lifetime::GetState<SR::D3D12::SRBridge::CommandStream>(list) != nullptr; }
} // namespace

// What both clients declare
#define FAKE_CLIENT(Device, Context, Input)                                                                                                              \
   std::shared_ptr<Session> CreateSession(Device*)                                                                                                       \
   {                                                                                                                                                     \
      const auto session = std::make_shared<Session>();                                                                                                  \
      helper = session.get();                                                                                                                            \
      sessions++;                                                                                                                                        \
      session->starts_in = 6;                                                                                                                            \
      return session;                                                                                                                                    \
   }                                                                                                                                                     \
                                                                                                                                                         \
   bool Connected(const Session& session) { return session.is_connected; }                                                                               \
                                                                                                                                                         \
   bool Reconnect(Session& session, Device*) { return session.Reconnect(); }                                                                             \
                                                                                                                                                         \
   std::string GetStatus(const Session& session) { return session.is_connected ? "" : "the helper is starting"; }                                        \
                                                                                                                                                         \
   bool Initialize(State& state, Type type)                                                                                                              \
   {                                                                                                                                                     \
      state.type = type;                                                                                                                                 \
      state.capabilities = {.initialized = true, .supported = Get(type).answer != Answer::Unavailable};                                                  \
      return state.capabilities.supported;                                                                                                               \
   }                                                                                                                                                     \
                                                                                                                                                         \
   bool IsPrepared(const Session& session, Type type) { return session.is_connected && session.prepared == type; }                                       \
                                                                                                                                                         \
   bool IsPreparing(const Session& session, Type type) { return session.is_connected && session.preparing == type; }                                     \
                                                                                                                                                         \
   std::expected<bool, Refusal> Prepare(Session& session, Context* context, Type type, const SettingsData&, const DrawParams&, const DrawInputs<Input>&) \
   {                                                                                                                                                     \
      if (!HasHelperStream(context))                                                                                                                     \
         return std::unexpected(Refusal{"the list has no stream"});                                                                                      \
      return session.Prepare(type);                                                                                                                      \
   }                                                                                                                                                     \
                                                                                                                                                         \
   void ReleaseTextures(Session& session) { releases += session.Release(); }                                                                             \
                                                                                                                                                         \
   void Deinit(State& state) { state = {}; }                                                                                                             \
                                                                                                                                                         \
   void ReleaseResources(State&) {}                                                                                                                      \
                                                                                                                                                         \
   bool UpdateSettings(State& state, Context*, const SettingsData&) { return ::Update(state, state.type); }                                              \
                                                                                                                                                         \
   bool Evaluate(State& state, Context* context, const DrawInputs<Input>&, const DrawParams&)                                                            \
   {                                                                                                                                                     \
      if (!HasHelperStream(context))                                                                                                                     \
      {                                                                                                                                                  \
         state.refusal = {"the list has no stream"};                                                                                                     \
         return false;                                                                                                                                   \
      }                                                                                                                                                  \
      if (Get(state.type).answer == Answer::Lost)                                                                                                        \
      {                                                                                                                                                  \
         static_cast<FakeSession&>(*state.session) = {.starts_in = 3};                                                                                   \
      }                                                                                                                                                  \
      return ::Evaluate(state, state.type);                                                                                                              \
   }                                                                                                                                                     \
                                                                                                                                                         \
   int GetJitterPhases(const State&) { return 8; }

namespace Luma::Effects::SR::Bridge {
struct Session : FakeSession
{
};

FAKE_CLIENT(ID3D11Device, ID3D11DeviceContext, ID3D11Resource)
} // namespace Luma::Effects::SR::Bridge

namespace Luma::Effects::SR::D3D12::SRBridge {
struct Session : FakeSession
{
};

FAKE_CLIENT(ID3D12Device, ID3D12GraphicsCommandList, ID3D12Resource)
} // namespace Luma::Effects::SR::D3D12::SRBridge
#endif

// ---- The rest of Core ----

namespace Luma {
void Log::Write(Level level, std::string_view message)
{
   if (level == Level::Error)
   {
      errors.emplace_back(message);
   }
}

Resolutions DeviceData::GetResolutions() const { return {}; }

FrameInfo DeviceData::GetFrameInfo() const { return {}; }

void DeviceData::MarkPass(PassMarker) {}

DeviceData* Devices::Find(Device) { return nullptr; }

Resolutions Devices::DefaultResolutions() { return {.output = IMAGE_SIZE, .render = IMAGE_SIZE}; }

bool Game::Registry::HasSupportedApi(ApiSet) { return true; }

bool Effects::FG::IsSelected() { return false; }

bool System::Modules::IsWine() { return false; }

void Effects::SR::LumaTaa::RegisterShaders() {}

namespace Settings {
bool Register(std::span<const Setting>, Kind) { return true; }

void Compatibility::Register(std::span<const Rule>) {}

bool IsEnabled() { return true; }

std::optional<Value> GetValue(std::string_view key)
{
   if (key == SR::Keys::SR_PROVIDER.key)
      return int32_t(choice);
   return key == SR::Keys::SR_DLSS_PRESET.key ? std::optional<Value>(dlss_preset) : std::nullopt;
}
} // namespace Settings

namespace Resources {
CB::LumaGlobalSettings LumaCBuffers::cb_luma_global_settings = {};

void LumaCBuffers::MarkSettingsDirty() {}

void Samplers::SetLodBiasOffset(Device, float) {}

const Pool::Options& Pool::GetOptions()
{
   static const Options options;
   return options;
}

Database::D3D11::EntryResource Database::FindResource(ID3D11Device*, uint64_t key)
{
   return {.resource = textures_11[std::ranges::find(BINDINGS, key, &SR::InputBinding<ID3D11Resource>::key) - BINDINGS.begin()]};
}

void Database::D3D12::ReferenceResources(ID3D12GraphicsCommandList*, ID3D12Device*, std::span<const uint64_t>, std::span<EntryResource> found)
{
   for (size_t i = 0; i < found.size(); i++)
      found[i].resource = textures_12[i];
}

void Database::D3D12::RestoreListState(ID3D12GraphicsCommandList*) {}

std::optional<Allocator::D3D11::Texture> Allocator::D3D11::Acquire(ID3D11Device*, uint64_t, const TextureDesc&, const SharedWith&)
{
   return has_stand_in ? std::optional(Texture{.resource = stand_in_11.Get()}) : std::nullopt;
}

std::optional<Allocator::D3D12::Texture> Allocator::D3D12::Acquire(ID3D12Device*, uint64_t, const TextureDesc&, D3D12_RESOURCE_STATES)
{
   return has_stand_in ? std::optional(Texture{.resource = stand_in_12.Get()}) : std::nullopt;
}

ID3D12Resource* Allocator::D3D12::Reference(ID3D12GraphicsCommandList*, ID3D12Device*, uint64_t) { return stand_in_12.Get(); }
} // namespace Resources

namespace Display::D3D11::D3D12Interop {
Context* GetOrCreate(ID3D11Device*) { return nullptr; }

Context* Find(ID3D11Device*) { return nullptr; }

void ReleaseTextures(Context&, std::span<const TextureSlot>) {}
} // namespace Display::D3D11::D3D12Interop

void Draw::D3D11::Save(ID3D11DeviceContext*, StateStack&) {}

void Draw::D3D11::Restore(ID3D11DeviceContext*, const StateStack&) {}
} // namespace Luma

// ---- The games ----

namespace {
struct Texture
{
   DXGI_FORMAT format;
   bool is_output = false, is_depth = false;
};

Texture GetTexture(size_t binding, DXGI_FORMAT depth)
{
   if (BINDINGS[binding].key == DB::Scene::DEPTH)
      return {.format = depth, .is_depth = true};
   return {.format = DXGI_FORMAT_R16G16B16A16_FLOAT, .is_output = BINDINGS[binding].usage == SR::InputUsage::Output};
}

// One draw a frame, then the present. Luma's state starts anew with each.
struct D3D11Game
{
   static constexpr std::string_view NAME = "D3D11";
   ComPtr<ID3D11Device> device;
   ComPtr<ID3D11DeviceContext> context;

   explicit D3D11Game(bool output_uav = true, DXGI_FORMAT depth = DXGI_FORMAT_R32_FLOAT)
   {
      constexpr D3D_FEATURE_LEVEL LEVEL = D3D_FEATURE_LEVEL_11_1;
      D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &LEVEL, 1, D3D11_SDK_VERSION, &device, nullptr, &context);
      const auto create = [&](const Texture& texture, bool has_uav) {
         const UINT bind = texture.is_depth && texture.format != DXGI_FORMAT_R32_FLOAT ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_SHADER_RESOURCE | (has_uav ? D3D11_BIND_UNORDERED_ACCESS : 0);
         const D3D11_TEXTURE2D_DESC desc = {IMAGE_SIZE.x, IMAGE_SIZE.y, 1, 1, texture.format, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0};
         ComPtr<ID3D11Texture2D> created;
         device->CreateTexture2D(&desc, nullptr, &created);
         return created;
      };
      for (size_t i = 0; i < BINDINGS.size(); i++)
      {
         const Texture texture = GetTexture(i, depth);
         textures_11[i] = BINDINGS[i].usage == SR::InputUsage::Optional ? nullptr : create(texture, texture.is_output && output_uav);
      }
      stand_in_11 = create({.format = DXGI_FORMAT_R16G16B16A16_FLOAT}, true);
      SR::CreateDeviceObjects(device.Get());
   }

   ~D3D11Game() { SR::ReleaseDeviceObjects(device.Get()); }

   bool Draw() { return SR::Draw(context.Get()); }
};

struct D3D12Game
{
   static constexpr std::string_view NAME = "D3D12";
   ComPtr<ID3D12Device> device;
   ComPtr<ID3D12CommandAllocator> allocator;
   ComPtr<ID3D12GraphicsCommandList> list;

   explicit D3D12Game(bool output_uav = true, DXGI_FORMAT depth = DXGI_FORMAT_R32_FLOAT)
   {
      ComPtr<IDXGIFactory4> factory;
      ComPtr<IDXGIAdapter> adapter;
      CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
      factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter));
      D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
      device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
      device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
      const auto create = [&](const Texture& texture, bool has_uav) {
         const D3D12_HEAP_PROPERTIES heap = {.Type = D3D12_HEAP_TYPE_DEFAULT};
         const D3D12_RESOURCE_DESC desc = {.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D, .Width = IMAGE_SIZE.x, .Height = IMAGE_SIZE.y, .DepthOrArraySize = 1, .MipLevels = 1, .Format = texture.format, .SampleDesc = {1, 0}, .Flags = has_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE};
         ComPtr<ID3D12Resource> created;
         device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&created));
         return created;
      };
      for (size_t i = 0; i < BINDINGS.size(); i++)
      {
         const Texture texture = GetTexture(i, depth);
         textures_12[i] = BINDINGS[i].usage == SR::InputUsage::Optional ? nullptr : create(texture, texture.is_output && output_uav);
      }
      stand_in_12 = create({.format = DXGI_FORMAT_R16G16B16A16_FLOAT}, true);
      SR::CreateDeviceObjects(device.Get());
   }

   // As if Luma owned the list, or the game
   void SetStream(bool has_stream)
   {
      if (has_stream)
         Hooks::Lifetime::SetState<SR::D3D12::SRBridge::CommandStream>(list.Get());
      else
         Hooks::Lifetime::RemoveState<SR::D3D12::SRBridge::CommandStream>(list.Get());
   }

   ~D3D12Game() { SR::ReleaseDeviceObjects(device.Get()); }

   bool Draw() { return SR::Draw(list.Get()); }
};

void Start(Provider provider)
{
   fakes = {};
   errors.clear();
   choice = provider;
   dlss_preset = 0;
   has_stand_in = true;
}

// Who drew, None for the game's own image
template <typename Game>
Type Frame(Game& game)
{
   const std::array before = fakes;
   Type shown = Type::None;
   if (game.Draw())
   {
      for (size_t i = 0; i < fakes.size(); i++)
         shown = fakes[i].drawn != before[i].drawn ? Type(i) : shown;
   }
   SR::UpdateAtPresent(game.device.Get());
   return shown;
}

template <typename Game>
Type Frames(Game& game, int count)
{
   Type shown = Type::None;
   for (int i = 0; i < count; i++)
      shown = Frame(game);
   return shown;
}

#if !defined(LUMA_USE_SR_BRIDGE)
template <typename Game>
void Test()
{
   const auto check = [](bool passed, std::string_view name) { Check(passed, std::format("{}: {}", Game::NAME, name)); };
   using enum Type;
   constexpr std::array ORDER = {Dlss, Fsr4, XeSS, Fsr3, LumaTaa};
   constexpr std::array CHOICES = {Provider::Dlss, Provider::Fsr4, Provider::XeSS, Provider::Fsr3, Provider::LumaTaa};
   for (size_t i = 0; i < ORDER.size(); i++)
   {
      const Type chosen = ORDER[i], next = chosen == Dlss ? Fsr4 : Dlss;
      const std::string name(SR::GetTypeName(chosen));
      {
         Start(CHOICES[i]);
         Get(chosen).answer = Answer::NotMade;
         Game game;
         SR::UpdateAtPresent(game.device.Get());
         check(Frame(game) == None && Frame(game) == next && SR::GetActiveType(game.device.Get()) == next, name + " refuses: the next one draws a frame later");
         check(Frames(game, 100) == next && Get(chosen).asked == 1, name + " refuses: it isn't asked every frame");
         const SR::RuntimeInfo info = SR::GetRuntimeInfo();
         check(info.active_provider == next && info.provider == CHOICES[i] && SR::GetRefusal(info) == name + " doesn't run: it made no context" && !SR::GetRetry(info).empty(),
            name + " refuses: the user is told which one runs and why, and the choice stays");
         check(errors == std::vector{std::format("{}: super resolution doesn't run with {}, it made no context", Game::NAME, name)}, name + " refuses: one line in the log");
         // A setting changes: tried once and unseen, and what that made is given back
         const int released = Get(chosen).released, drawn = Get(next).drawn;
         dlss_preset = 1;
         check(Frames(game, 100) == next && Get(next).drawn == drawn + 100 && Get(chosen).asked == 2 && Get(chosen).released == released + 1, name + " refuses: a try that fails is unseen");
         dlss_preset = 2;
         Get(chosen).answer = Answer::Draws;
         check(Frames(game, 2) == chosen && SR::GetRefusal(SR::GetRuntimeInfo()).empty(), name + " draws again after a setting changed");
      }
      {
         Start(CHOICES[i]);
         Get(chosen).answer = Answer::Fails;
         Game game;
         SR::UpdateAtPresent(game.device.Get());
         check(Frames(game, 2) == None && SR::GetActiveType(game.device.Get()) == chosen && Frame(game) == None && Frame(game) == next && Frames(game, 100) == next && Get(chosen).asked == 3,
            name + " fails: three draws in a row give it up");
      }
      {
         Start(CHOICES[i]);
         Get(chosen).answer = Answer::Unavailable;
         Game game;
         SR::UpdateAtPresent(game.device.Get());
         check(Frame(game) == next && Get(chosen).asked == 0 && SR::GetRefusal(SR::GetRuntimeInfo()) == name + " isn't available (see Luma.log)" && SR::GetRuntimeInfo().provider == CHOICES[i],
            name + " isn't there: the next one draws at once, and the user is told");
      }
   }
   {
      Start(Provider::Auto);
      for (Fake& fake : fakes)
         fake.answer = Answer::NotMade;
      Game game;
      SR::UpdateAtPresent(game.device.Get());
      check(Frames(game, 100) == None && SR::GetActiveType(game.device.Get()) == None && std::ranges::all_of(fakes, [](const Fake& fake) { return fake.asked == 1; }) && errors.size() == ORDER.size(),
         "all refuse: each is asked once, and the game's own image is left");
   }
   {
      Start(Provider::Auto);
      Get(Dlss).answer = Answer::NotReady;
      Game game;
      SR::UpdateAtPresent(game.device.Get());
      check(Frames(game, 100) == None && SR::GetActiveType(game.device.Get()) == Dlss && Get(Dlss).asked == 100 && errors.empty(), "what isn't ready yet is waited for");
   }
   {
      Start(Provider::Auto);
      has_stand_in = false;
      Game game(/*output_uav*/ false);
      SR::UpdateAtPresent(game.device.Get());
      check(Frames(game, 100) == None && std::ranges::all_of(fakes, [](const Fake& fake) { return fake.asked == 0; }) && errors.size() == 1, "without the output's stand-in no provider is blamed");
      has_stand_in = true;
      dlss_preset = 1;
      check(Frames(game, 2) == Dlss, "with it the same one draws");
   }
}

// FSR 3 reads no depth stencil on D3D11, and the game only converts it for the provider that is active
void TestDepthStencil()
{
   for (const DXGI_FORMAT depth : {DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R32_FLOAT})
   {
      Start(Provider::Fsr3);
      Get(Type::Fsr3).answer = Answer::NotMade;
      D3D11Game game(true, depth);
      SR::UpdateAtPresent(game.device.Get());
      Frames(game, 2);
      Get(Type::Fsr3).answer = Answer::Draws;
      dlss_preset = 1;
      const bool can_read = depth == DXGI_FORMAT_R32_FLOAT;
      const bool promises = SR::GetRetry(SR::GetRuntimeInfo()).contains("resolution changes");
      Check(promises == can_read, can_read ? "D3D11: the user is told that FSR 3 is asked again" : "D3D11: the user is told to pick FSR 3 again");
      Check(Frames(game, 2) == (can_read ? Type::Fsr3 : Type::Dlss) && Get(Type::Fsr3).asked == (can_read ? 2 : 1),
         can_read ? "D3D11: FSR 3 is tried with a depth it can read" : "D3D11: FSR 3 isn't tried with a depth stencil");
      if (!can_read)
      {
         choice = Provider::Dlss;
         Frame(game);
         choice = Provider::Fsr3;
         Check(Frames(game, 2) == Type::Fsr3, "D3D11: FSR 3 draws once it's picked again");
      }
   }
}

// The GPU still uses what a failed try made, so a provider may keep it then
void TestReleaseAfterTry()
{
   Start(Provider::Fsr4);
   Get(Type::Fsr4).answer = Answer::NotMade;
   D3D11Game game;
   SR::UpdateAtPresent(game.device.Get());
   const int idle = int(Resources::Pool::GetOptions().idle_evict_frames) + 2;
   Frames(game, idle);
   const int released = Get(Type::Fsr4).released;
   dlss_preset = 1;
   Frames(game, idle);
   Check(released == 1 && Get(Type::Fsr4).asked == 2 && Get(Type::Fsr4).released == 3, "D3D11: what a failed try made is released again later");
}

void TestMasks()
{
   D3D12Game game;
   const size_t mask = std::ranges::find(BINDINGS, DB::Sr::REACTIVE, &SR::InputBinding<ID3D11Resource>::key) - BINDINGS.begin();
   textures_12[mask] = stand_in_12;
   for (const auto& [provider, type] : {std::pair{Provider::Dlss, Type::Dlss}, {Provider::Fsr4, Type::Fsr4}, {Provider::XeSS, Type::XeSS}, {Provider::Fsr3, Type::Fsr3}, {Provider::LumaTaa, Type::LumaTaa}})
   {
      Start(provider);
      SR::UpdateAtPresent(game.device.Get());
      const bool gets_mask = type != Type::Dlss;
      Check(Frame(game) == type && Get(type).has_mask == gets_mask, std::format("D3D12: {} {} the reactive mask", SR::GetTypeName(type), gets_mask ? "gets" : "doesn't get"));
   }
}

void TestPresent()
{
   Start(Provider::LumaTaa);
   prepared_pipelines = retired_releases = 0;
   {
      D3D12Game game;
      SR::UpdateAtPresent(game.device.Get());
      Check(prepared_pipelines == 0, "D3D12: no pipeline of Luma TAA's before the game's first draw tells which one it needs");
      SR::Draw(game.list.Get(), {.render_size = Math::uint2{32, 32}});
      SR::UpdateAtPresent(game.device.Get());
      Check(prepared_pipelines == 1 && prepared_settings.render_width == 32, "D3D12: then the draw's");
   }
   Start(Provider::Dlss);
   prepared_pipelines = retired_releases = 0;
   D3D12Game game;
   SR::UpdateAtPresent(game.device.Get());
   Check(Frames(game, 10) == Type::Dlss && prepared_pipelines == 0 && retired_releases == 11, "D3D12: none while DLSS draws, whose old features go at the presents");
   choice = Provider::LumaTaa;
   SR::UpdateAtPresent(game.device.Get());
   Check(prepared_pipelines == 1 && Get(Type::LumaTaa).asked == 0, "D3D12: once Luma TAA is chosen it's prepared before its first draw");
   Check(Frames(game, 10) == Type::LumaTaa && retired_releases == 22, "D3D12: DLSS's features also go while another one draws");
   choice = Provider::None;
   SR::UpdateAtPresent(game.device.Get());
   Check(Frames(game, 10) == Type::None && retired_releases == 33, "D3D12: and while none does");
   Start(Provider::Dlss);
   for (Fake& fake : fakes)
      fake.answer = Answer::NotMade;
   Get(Type::LumaTaa).answer = Answer::Draws;
   prepared_pipelines = 0;
   D3D12Game other;
   SR::UpdateAtPresent(other.device.Get());
   Check(Frames(other, 20) == Type::LumaTaa && prepared_pipelines >= Get(Type::LumaTaa).drawn, "D3D12: Luma TAA is also prepared when it stands in");
}

void TestLostDevice()
{
   Start(Provider::Auto);
   D3D12Game game;
   SR::UpdateAtPresent(game.device.Get());
   Check(Frame(game) == Type::Dlss, "D3D12: DLSS draws");
   ComPtr<ID3D12Device5> device;
   game.device.As(&device);
   device->RemoveDevice();
   Get(Type::Dlss).answer = Answer::NotMade;
   Check(FAILED(device->GetDeviceRemovedReason()) && Frames(game, 10) == Type::None && Get(Type::Fsr4).asked == 0 && errors.empty(), "D3D12: a device that is lost is no provider's fault");
}
#else
template <typename Game>
void TestHelper()
{
   using enum Type;
   const auto get_info = [] { return SR::GetRuntimeInfo(); };
   const auto check = [](bool passed, std::string_view name) { Check(passed, std::format("{}: {}", Game::NAME, name)); };
   const auto set_stream = [](Game& game) {
      if constexpr (requires { game.SetStream(true); })
         game.SetStream(true);
   };
   Start(Provider::Dlss);
   Game game;
   set_stream(game);
   SR::UpdateAtPresent(game.device.Get());
   check(Frame(game) == LumaTaa && SR::GetRefusal(get_info()) == "DLSS isn't available: the helper is starting" && get_info().provider == Provider::Dlss, "helper: Luma TAA draws while it starts, and the user is told");
   while (!helper->is_connected)
      Frame(game);
   check(Frame(game) == LumaTaa && SR::GetPreparationStatus(get_info()) == "DLSS is being prepared, Luma TAA runs until then", "helper: and while it prepares DLSS");
   check(Frames(game, 5) == Dlss && Frames(game, 100) == Dlss && helper->prepares == 1 && errors.empty(), "helper: then DLSS does");

   // The user prefers Luma TAA: the helper gives back what it has, once
   releases = 0;
   choice = Provider::LumaTaa;
   const int idle = int(Resources::Pool::GetOptions().idle_evict_frames);
   check(Frames(game, idle - 10) == LumaTaa && releases == 0, "helper: it keeps what it has for a while after another choice");
   check(Frames(game, idle) == LumaTaa && releases == 1, "helper: then it gives it back");
   choice = Provider::Dlss;
   check(Frames(game, 20) == Dlss && helper->prepares == 2 && releases == 1 && errors.empty(), "helper: DLSS is prepared again when it's picked");

   // Another choice while it prepares, for longer than it would keep what it has
   prepare_calls = idle + 30;
   releases = 0;
   helper->prepared = None;
   check(Frames(game, 10) == LumaTaa && SR::GetRuntimeInfo().backends[size_t(Dlss)].preparing, "helper: a long preparation");
   choice = Provider::LumaTaa;
   check(Frames(game, idle + 10) == LumaTaa && releases == 0, "helper: another choice meanwhile, it can't give anything back yet");
   check(Frames(game, idle + 100) == LumaTaa && releases == 1, "helper: it does once it can");
   choice = Provider::Dlss;
   check(Frames(game, idle + 20) == LumaTaa && Frames(game, 20) == Dlss && releases == 1, "helper: what it prepares for so long is kept when it's the choice");
   prepare_calls = 3;

   // It refuses to prepare
   Get(Dlss).answer = Answer::NotMade;
   dlss_preset = 1;
   helper->prepared = None;
   helper->prepares = 0;
   check(Frames(game, 20) == Fsr4 && SR::GetRefusal(get_info()) == "DLSS doesn't run: the helper couldn't prepare it" && get_info().provider == Provider::Dlss, "helper: one that it can't prepare gives the draw to the next one");
   check(Frames(game, 100) == Fsr4 && helper->prepares == 2 && errors.size() == 1, "helper: each is prepared once");

   // It fails at the draws
   Get(Fsr4).answer = Answer::Fails;
   check(Frames(game, 20) == XeSS && errors.size() == 2, "helper: so does one that fails at the draws");

   // It ends with a draw: it's no refusal, the same one goes on
   Get(XeSS).answer = Answer::Lost;
   Frame(game);
   Get(XeSS).answer = Answer::Draws;
   check(Frame(game) == LumaTaa && Frames(game, 20) == XeSS && errors.size() == 2, "helper: lost, it's started again and Luma TAA draws meanwhile");

   // All of its providers were refused for longer than it keeps its memory, then the user changes a setting. What it prepares next has to be kept for the draws.
   Start(Provider::Dlss);
   for (const Type type : {Dlss, Fsr4, XeSS, Fsr3})
      Get(type).answer = Answer::NotMade;
   helper->prepared = None;
   releases = 0;
   check(Frames(game, idle + 100) == LumaTaa && releases > 0, "helper: it gives back what it has after it refused all");
   for (const Type type : {Dlss, Fsr4, XeSS, Fsr3})
      Get(type).answer = Answer::Draws;
   prepare_calls = 4; // The preparation ends at a present, not in a draw
   dlss_preset = 1;
   check(Frames(game, 30) == Dlss, "helper: one that it refused draws once it's asked again");
   prepare_calls = 3;

   {
      Start(Provider::XeSS);
      Get(XeSS).answer = Answer::Unavailable;
      Game other;
      set_stream(other);
      SR::UpdateAtPresent(other.device.Get());
      do // On D3D12 the first draw starts it
         Frame(other);
      while (!helper->is_connected);
      Frame(other);
      check(SR::GetRefusal(get_info()) == "XeSS isn't available (see Luma-Upscaler.log)", "helper: one it doesn't have, the user is told of its log");
   }
}

// A 32 bit D3D12 game's own lists can't wait for the helper
void TestStreams()
{
   {
      Start(Provider::Dlss);
      sessions = 0;
      D3D12Game game;
      SR::UpdateAtPresent(game.device.Get());
      Check(Frames(game, 100) == Type::LumaTaa && sessions == 0 && errors.empty(), "D3D12: no helper is started for a game that only has its own lists, and Luma TAA draws");
      Check(SR::GetRefusal(SR::GetRuntimeInfo()).contains("command lists that Luma owns"), "D3D12: and the user is told");
      game.SetStream(true);
      Check(Frames(game, 20) == Type::Dlss && sessions == 1, "D3D12: a list of Luma's own starts it");
      game.SetStream(false);
      Check(Frames(game, 20) == Type::LumaTaa && Frames(game, 100) == Type::LumaTaa && errors.size() == 4, "D3D12: a list of the game's after that is Luma TAA's, each of the helper's refuses it once");
   }
   // Without Luma TAA nobody draws in those, which the others don't wait for
   Start(Provider::Dlss);
   Get(Type::LumaTaa).answer = Answer::Unavailable;
   D3D12Game game;
   game.SetStream(true);
   Check(Frames(game, 20) == Type::Dlss, "D3D12: the helper's without Luma TAA");
   game.SetStream(false);
   Check(Frames(game, 20) == Type::None, "D3D12: nobody draws in a list of the game's");
   game.SetStream(true);
   Check(Frames(game, 20) == Type::Dlss, "D3D12: a refused list doesn't refuse Luma's own");
}
#endif
} // namespace

int main()
{
   std::setvbuf(stdout, nullptr, _IONBF, 0);
   SR::SetOptions({.enable = true});
#if defined(LUMA_USE_SR_BRIDGE)
   TestHelper<D3D11Game>();
   TestHelper<D3D12Game>();
   TestStreams();
#else
   Test<D3D11Game>();
   Test<D3D12Game>();
   TestDepthStencil();
   TestReleaseAfterTry();
   TestMasks();
   TestPresent();
   TestLostDevice();
#endif
   std::printf("%d failures\n", failures);
   return failures;
}
