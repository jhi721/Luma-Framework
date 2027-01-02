#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/Vulkan/VulkanSRBridge.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <expected>
#include <format>
#include <utility>

#include "Draw/Draw.hpp"
#include "Draw/Vulkan/VulkanDrawObjects.hpp"
#include "Effects/SuperResolution/SRBridgeSession.hpp"
#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "Resources/Vulkan/VulkanImports.hpp"
#include "Resources/Vulkan/VulkanResourceDatabase.hpp"
#include "Shaders/Shaders.hpp"
#include "System/Modules.hpp"
#include "Tracking/Vulkan/VulkanObjects.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Vulkan/VulkanFormat.hpp"

namespace Luma::Effects::SR::Vulkan::SRBridge {
namespace {
namespace DB = Luma::Resources::Database;
namespace Imports = Luma::Resources::Imports::Vulkan;
namespace Splits = Tracking::Vulkan::Splits;
using DB::Vulkan::Image;
using Hooks::Vulkan::DeviceDispatch;
using SR::Bridge::Command;
using SR::Bridge::Handle;
using SR::Bridge::REPLY_TIMEOUT;
using SR::Bridge::TextureInfo;
using SR::Bridge::TEXTURES;
constexpr auto& BINDINGS = INPUT_BINDINGS<Image>;
static_assert(BINDINGS.size() == TEXTURES);
constexpr size_t OUTPUT = std::ranges::find(BINDINGS, InputUsage::Output, &InputBinding<Image>::usage) - BINDINGS.begin();

struct Pass
{
   uint64_t shader;
   bool linear_first = false;
};

constexpr Pass SEED = {"SRBridgeSeed_CS"_h, true}, COPY = {"Copy_CS"_h}, COPY_DEPTH = {"CopyDepth_CS"_h};

// Of the draws of one helper. Their command buffers keep them.
struct Fences
{
   Imports::Semaphore inputs; // Signaled by the game's queues only, waited for by the helper
   Imports::Semaphore outputs; // The other way around: it's at its highest value once the helper is gone, which ends the queues' waits
   Imports::Semaphore copied; // Between the game's queues
};

struct Textures
{
   std::array<TextureInfo, TEXTURES> infos = {};
   std::array<Imports::AllocatedImage, TEXTURES> allocated;
   std::array<Image, TEXTURES> images;
};

// None of them sRGB: the helper's shaders write them too
VkFormat GetSharedFormat(size_t binding, VkFormat source)
{
   const auto field = BINDINGS[binding].field;
   if (field == &DrawInputs<Image>::output_color || field == &DrawInputs<Image>::source_color)
      return VK_FORMAT_R16G16B16A16_SFLOAT;
   if (field == &DrawInputs<Image>::depth_buffer || field == &DrawInputs<Image>::exposure)
      return VK_FORMAT_R32_SFLOAT;
   if (field == &DrawInputs<Image>::motion_vectors)
      return source == VK_FORMAT_R16G16_SFLOAT || source == VK_FORMAT_R16G16B16A16_SFLOAT ? VK_FORMAT_R16G16_SFLOAT : VK_FORMAT_R32G32_SFLOAT;
   return VK_FORMAT_R16_SFLOAT;
}

struct Connection : SR::Bridge::Helper
{
   std::shared_ptr<Imports::Owner> owner;
   std::shared_ptr<const Fences> fences;
   std::shared_ptr<const Textures> textures;
   std::optional<std::array<TextureInfo, TEXTURES>> creating; // Those it was asked for
   ULONGLONG create_deadline = 0;
   std::atomic<uint64_t> value = 0; // The last one handed over with
   uint64_t copied = 0; // And the last one whose output is copied back, on `queue`
   VkQueue queue = VK_NULL_HANDLE;
   std::shared_ptr<const RecordedDraw> sent; // Without its reply yet
   PTP_TIMER watchdog = nullptr;
   std::atomic<bool> was_late = false; // The watchdog ended it

   ~Connection()
   {
      Disarm();
      if (watchdog)
         CloseThreadpoolTimer(watchdog);
      pending |= was_late; // It's ending already, also when `reply` was set for it
      Stop();
      EndWaits();
   }

   // The game's queues get all they wait for. The driver does it too once the process is gone, but that can take it seconds.
   void EndWaits() const
   {
      if (!fences)
         return;
      const VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, .semaphore = fences->outputs.handle, .value = value + 1};
      uint64_t reached = 0;
      if (owner->functions.GetSemaphoreCounterValue(owner->device, signal.semaphore, &reached) == VK_SUCCESS && reached < signal.value)
         owner->functions.SignalSemaphore(owner->device, &signal);
   }

   // The game may wait for the queue without another present: only the helper's end lets it go on
   void Arm(DWORD timeout)
   {
      if (!watchdog)
         watchdog = CreateThreadpoolTimer(&End, this, nullptr);
      ULARGE_INTEGER due = {.QuadPart = ULONGLONG(-10000LL * timeout)};
      FILETIME time = {due.LowPart, due.HighPart};
      if (watchdog)
         SetThreadpoolTimer(watchdog, &time, 0, 0);
   }

   static void CALLBACK End(PTP_CALLBACK_INSTANCE, void* connection, PTP_TIMER)
   {
      auto& late = *static_cast<Connection*>(connection);
      // The reply may be there without the game having asked for it
      if (WaitForSingleObject(late.reply.Get(), 0) != WAIT_OBJECT_0)
      {
         late.was_late = true;
         TerminateProcess(late.process.Get(), ERROR_TIMEOUT);
         late.EndWaits();
      }
      SetEvent(late.reply.Get()); // Also for who waits for one that is still ending
   }

   void Disarm() const
   {
      if (!watchdog)
         return;
      SetThreadpoolTimer(watchdog, nullptr, 0, 0);
      WaitForThreadpoolTimerCallbacks(watchdog, TRUE);
   }

   std::expected<void, Imports::AllocationError> ImportFences(const std::shared_ptr<Imports::Owner>& device_owner)
   {
      owner = device_owner;
      auto imported = std::make_shared<Fences>();
      // All handles are closed, also after an error
      auto inputs = Imports::ImportFence(owner, Imports::TakeHandle(message->fence));
      auto outputs = Imports::ImportFence(owner, Imports::TakeHandle(message->output_fence));
      auto own = Imports::CreateTimeline(owner);
      for (auto* const semaphore : {&inputs, &outputs, &own})
      {
         if (!*semaphore)
            return std::unexpected(semaphore->error());
      }
      imported->inputs = std::move(*inputs);
      imported->outputs = std::move(*outputs);
      imported->copied = std::move(*own);
      fences = std::move(imported);
      return {};
   }
};
} // namespace

struct RecordedDraw
{
   std::shared_ptr<Session> session;
   // Of the helper it was recorded for
   std::shared_ptr<const Fences> fences;
   std::shared_ptr<const Textures> textures;
   VkCommandBuffer part = VK_NULL_HANDLE; // That copies the output back
   Type type = Type::None;
   SettingsData settings;
   DrawParams params;
   std::shared_ptr<const Request> request;
};

struct Session : SR::Bridge::HelperSession<Connection>
{
   std::mutex mutex; // For all of it
   std::optional<LUID> adapter;
   std::string refusal; // Why the device can't have the helper
   bool has_pipelines = false;
   std::vector<Outcome> outcomes;
};

namespace {
void Refuse(Session& session, std::string reason)
{
   Log::Warning("SR bridge: DLSS, FSR and XeSS don't run in this game, {}", reason);
   session.connection.reset();
   session.refusal = std::move(reason);
}

std::string GetProcessStatus(const Connection& connection)
{
   return connection.was_late ? SR::Bridge::DescribeExitCode(ERROR_TIMEOUT) : connection.DescribeExit();
}

void AddOutcome(Session& session, const RecordedDraw& draw)
{
   session.outcomes.push_back({.type = draw.type, .request = draw.request});
}

// Waits for the reply the helper owes. False when it's gone, or was ended for it.
bool Settle(Session& session)
{
   Connection* const connection = session.connection.get();
   if (!connection || !connection->sent)
      return connection != nullptr;
   const std::shared_ptr<const RecordedDraw> draw = std::exchange(connection->sent, nullptr);
   // Without a watchdog it's this wait that ends it
   const bool replied = connection->Receive(REPLY_TIMEOUT + 1000) && !connection->was_late;
   connection->Disarm();
   if (!replied)
   {
      Log::Warning("SR bridge: no reply from Luma-Upscaler.exe for {} ({})", GetTypeName(draw->type), GetProcessStatus(*connection));
      session.DropFailed();
      AddOutcome(session, *draw);
      session.outcomes.back().gave_up = session.attempts.HasGivenUp();
      return false;
   }
   const SR::Bridge::Message& message = *connection->message;
   const bool drew = message.success != 0;
   if (drew)
      session.attempts.OnFrame();
   session.outcomes.push_back({.type = draw->type,
      .request = draw->request,
      .replied = true,
      .drew = drew,
      .supported = message.providers[size_t(draw->type)].supported != 0,
      .phases = int(message.phases)});
   return true;
}

void Send(Session& session, std::shared_ptr<const RecordedDraw> draw, uint64_t value)
{
   Connection& connection = *session.connection;
   SR::Bridge::Message& message = *connection.message;
   SR::Bridge::SetFrame(message, draw->type, draw->settings, draw->params);
   message.input_value = value;
   connection.Arm(REPLY_TIMEOUT);
   connection.sent = std::move(draw);
   if (!connection.Send(Command::Draw))
      TerminateProcess(connection.process.Get(), ERROR_BROKEN_PIPE); // Its queue's wait ends then
}

Imports::ImageDesc GetImageDesc(const TextureInfo& info)
{
   constexpr VkImageUsageFlags USAGE = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
   return {.type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE_BIT, .format = Utils::Format::Vulkan::FromDXGI(DXGI_FORMAT(info.format)), .extent = {info.width, info.height}, .usage = USAGE};
}

std::expected<void, Refusal> CheckTextures(const DeviceDispatch& dispatch, const std::array<TextureInfo, TEXTURES>& infos)
{
   const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
   for (const TextureInfo& info : infos)
   {
      if (info.width && (!instance || !Imports::CanImport(*instance, dispatch.physical_device, GetImageDesc(info))))
         return std::unexpected(Refusal{std::format("the device can't share a texture of {}x{} with the 64 bit helper (DXGI_FORMAT {})", info.width, info.height, info.format)});
   }
   return {};
}

// Of an idle helper. IsIdle takes the reply.
void AskForTextures(Connection& connection, const std::array<TextureInfo, TEXTURES>& infos)
{
   connection.textures.reset(); // The old ones go with the last command buffer that uses them
   std::ranges::copy(infos, connection.message->create);
   connection.creating = infos;
   connection.create_deadline = GetTickCount64() + REPLY_TIMEOUT;
   connection.Send(Command::Create);
}

// The textures that the helper made
std::expected<std::shared_ptr<const Textures>, Refusal> ImportTextures(Connection& connection, const DeviceDispatch& dispatch, const std::array<TextureInfo, TEXTURES>& infos)
{
#if DEVELOPMENT
   MEMORYSTATUSEX before = {.dwLength = sizeof(before)}, after = before;
   GlobalMemoryStatusEx(&before);
#endif
   const bool created = connection.message->success != 0;
   auto textures = std::make_shared<Textures>();
   textures->infos = infos;
   std::string error = created ? "" : "the 64 bit helper made no textures (see Luma-Upscaler.log)";
   for (size_t i = 0; i < TEXTURES; i++)
   {
      Handle handle = Imports::TakeHandle(connection.message->textures[i]);
      if (!created || !infos[i].width || !error.empty())
         continue;
      const Imports::ImageDesc desc = GetImageDesc(infos[i]);
      auto imported = Imports::ImportImage(DB::Vulkan::GetOwner(dispatch), std::move(handle), desc);
      if (!imported)
      {
         error = std::format("a texture of the 64 bit helper couldn't be imported ({}, {})", imported.error().step, int32_t(imported.error().result));
         continue;
      }
      textures->allocated[i] = std::move(*imported);
      textures->images[i] = {.image = textures->allocated[i].handle,
         .format = desc.format,
         .extent = {desc.extent.width, desc.extent.height, 1},
         .range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
         .usage = desc.usage,
         .layout = VK_IMAGE_LAYOUT_GENERAL};
   }
   if (!error.empty())
      return std::unexpected(Refusal{std::move(error), true});
#if DEVELOPMENT
   GlobalMemoryStatusEx(&after);
   uint64_t size = 0;
   for (const Imports::AllocatedImage& image : textures->allocated)
      size += image.size;
   Log::Info("SR bridge: textures of {:.1f} MiB for {}x{}, which take {:.1f} MiB of the game's address space ({:.0f} MiB are left)", double(size) / (1 << 20), infos[OUTPUT].width, infos[OUTPUT].height,
      (double(before.ullAvailVirtual) - double(after.ullAvailVirtual)) / (1 << 20), double(after.ullAvailVirtual) / (1 << 20));
#endif
   return textures;
}

// False while the helper has something else to do than a draw, and once it's lost. Never waits.
std::expected<bool, Refusal> IsIdle(Session& session, const DeviceDispatch& dispatch)
{
   if (!session.IsIdle())
      return false;
   Connection& connection = *session.connection;
   if (!connection.creating)
      return true;
   if (connection.Receive(0))
   {
      const std::array<TextureInfo, TEXTURES> infos = *std::exchange(connection.creating, std::nullopt);
      auto imported = ImportTextures(connection, dispatch, infos);
      if (!imported)
         return std::unexpected(std::move(imported.error()));
      connection.textures = std::move(*imported);
      return true;
   }
   if (WaitForSingleObject(connection.process.Get(), 0) == WAIT_TIMEOUT && GetTickCount64() < connection.create_deadline)
      return false;
   Log::Warning("SR bridge: Luma-Upscaler.exe made no textures ({})", GetProcessStatus(connection));
   TerminateProcess(connection.process.Get(), ERROR_TIMEOUT);
   session.DropFailed();
   return false;
}

// Requests all of them. False while one isn't ready.
bool HasPipelines(const DeviceDispatch& dispatch)
{
   bool has_all = true;
   for (const Pass& pass : {SEED, COPY, COPY_DEPTH})
      has_all &= Draw::Vulkan::PreparePipeline(dispatch, pass.shader, pass.linear_first);
   return has_all;
}

// The first part: the inputs for the helper, and what's shown without it
bool RecordInputs(VkCommandBuffer command_buffer, const Textures& textures, const DrawInputs<Image>& inputs, const SettingsData& settings, const DrawParams& params)
{
   constexpr std::string_view NAME = "Super Resolution inputs";
   const VkExtent3D color_size = inputs.source_color->GetSize();

   const struct
   {
      uint32_t output_size[2];
      float uv_scale[2];
      float max_uv[2];
   } constants = {{settings.output_width, settings.output_height},
      {float(params.render_width) / float(color_size.width), float(params.render_height) / float(color_size.height)},
      {(float(params.render_width) - 0.5f) / float(color_size.width), (float(params.render_height) - 0.5f) / float(color_size.height)}};

   if (!Draw::Vulkan::DispatchCompute(command_buffer,
          {.name = NAME,
             .shader = SEED.shader,
             .inputs = {.sources = {inputs.source_color, 1}, .constants = std::as_bytes(std::span(&constants, 1)), .linear_first = SEED.linear_first},
             .outputs = {textures.images[OUTPUT]},
             .groups = {(settings.output_width + 7) / 8, (settings.output_height + 7) / 8, 1}}))
      return false;
   for (size_t i = 0; i < TEXTURES; i++)
   {
      const Image* const input = inputs.*BINDINGS[i].field;
      if (!input || i == OUTPUT)
         continue;
      // Only the render area: the rest of a dynamic resolution's image is stale. The exposure isn't an image of the scene.
      const VkExtent3D size = input->GetSize();
      const bool is_whole = BINDINGS[i].field == &DrawInputs<Image>::exposure;
      const uint32_t width = is_whole ? size.width : std::min(size.width, params.render_width), height = is_whole ? size.height : std::min(size.height, params.render_height);
      if (!Draw::Vulkan::DispatchCompute(command_buffer,
             {.name = NAME,
                .shader = BINDINGS[i].field == &DrawInputs<Image>::depth_buffer ? COPY_DEPTH.shader : COPY.shader,
                .inputs = {.sources = {input, 1}},
                .outputs = {textures.images[i]},
                .groups = {(width + 7) / 8, (height + 7) / 8, 1}}))
         return false;
   }
   return true;
}
} // namespace

void RegisterShaders()
{
   Shaders::Files::AddCustom({.name = "SRBridgeSeed_CS", .file = "Core/Luma_SRBridgeSeed_CS.hlsl", .target = "cs_5_0"});
}

std::shared_ptr<Session> CreateSession()
{
   return std::make_shared<Session>();
}

bool Connect(Session& session, const DeviceDispatch& dispatch)
{
   std::scoped_lock lock(session.mutex);
   if (!session.refusal.empty())
      return false;
   if (!session.adapter)
   {
      const std::shared_ptr<Hooks::Vulkan::InstanceDispatch> instance = Hooks::Vulkan::FindInstance(dispatch.physical_device);
      std::expected<LUID, std::string> adapter = std::unexpected("the instance isn't known");
      if (System::Modules::IsWine()) // It can't open a D3D fence of another process
         adapter = std::unexpected("they need Windows in a 32-bit game");
      else if (!dispatch.creation.HasStorageWithoutFormat())
         adapter = std::unexpected("the device can't use storage images without their format in the shader");
      else if (!dispatch.splits)
         adapter = std::unexpected("its command buffers aren't followed");
      else if (instance)
         adapter = Imports::GetAdapter(*instance, dispatch);
      if (!adapter)
      {
         Refuse(session, std::move(adapter.error()));
         return false;
      }
      session.adapter = *adapter;
   }
   session.IsIdle(); // Takes the reply to a Prepare that no draw asks about anymore
   if (session.IsConnected())
      return true;
   // Lost with a request, it waits before it starts again
   (void)IsIdle(session, dispatch);
   if (session.connection && session.connection->ready && Settle(session))
      Log::Warning("SR bridge: Luma-Upscaler.exe ended, it's started again");
   if (!session.Connect([&](Connection& connection) { return connection.Launch(*session.adapter, nullptr); }))
      return false;
   if (const auto imported = session.connection->ImportFences(DB::Vulkan::GetOwner(dispatch)); !imported)
   {
      Refuse(session, std::format("the device couldn't import the helper's fences ({}, {})", imported.error().step, int32_t(imported.error().result)));
      return false;
   }
   return true;
}

bool IsRefused(Session& session)
{
   std::scoped_lock lock(session.mutex);
   return !session.refusal.empty();
}

std::string GetStatus(Session& session)
{
   std::scoped_lock lock(session.mutex);
   if (!session.refusal.empty())
      return session.refusal;
   return session.HelperSession::GetStatus();
}

void Finish(Session& session)
{
   std::scoped_lock lock(session.mutex);
   Settle(session);
}

std::expected<bool, Refusal> Prepare(Session& session, const DeviceDispatch& dispatch, Type type, const SettingsData& settings, const DrawParams& params, std::span<const Image, TEXTURES> images)
{
   SR::Bridge::Preparation wanted = {.type = type, .settings = settings};
   for (size_t i = 0; i < TEXTURES; i++)
   {
      if (!images[i])
         continue;
      const VkExtent3D size = i == OUTPUT ? VkExtent3D{settings.output_width, settings.output_height, 1} : images[i].GetSize();
      wanted.textures[i] = {size.width, size.height, uint32_t(Utils::Format::Vulkan::ToDXGI(GetSharedFormat(i, images[i].format)))};
   }
   std::scoped_lock lock(session.mutex);
   if (!session.IsConnected())
      return false;
   const std::expected<bool, Refusal> is_idle = IsIdle(session, dispatch);
   if (!is_idle || !*is_idle)
      return is_idle;
   const bool has_textures = session.connection->textures && session.connection->textures->infos == wanted.textures;
   if (session.connection->prepared == wanted && has_textures)
      return session.has_pipelines;
   if (std::expected<void, Refusal> checked = CheckTextures(dispatch, wanted.textures); !checked)
      return std::unexpected(std::move(checked.error()));
   if (!Settle(session)) // It has the last draw since the last present, or for longer than that
      return false;
   const std::expected<bool, std::string> ready = session.preparations.Ask(*session.connection, wanted, params, GetTickCount64());
   if (!ready)
      return std::unexpected(Refusal{ready.error(), true});
   if (*ready)
      AskForTextures(*session.connection, wanted.textures);
   return false;
}

bool IsPrepared(Session& session, Type type)
{
   std::scoped_lock lock(session.mutex);
   return session.IsPrepared(type) && session.connection->textures && session.has_pipelines;
}

bool IsPreparing(Session& session, Type type)
{
   std::scoped_lock lock(session.mutex);
   return session.IsPreparing(type);
}

void PreparePipelines(Session& session, const DeviceDispatch& dispatch)
{
   std::scoped_lock lock(session.mutex);
   if (session.refusal.empty())
      session.has_pipelines = HasPipelines(dispatch);
}

void ReleaseTextures(Session& session, const DeviceDispatch& dispatch)
{
   std::scoped_lock lock(session.mutex);
   if (!session.connection || !session.connection->has_memory || !session.IsConnected() || !IsIdle(session, dispatch).value_or(false) || !Settle(session))
      return;
   session.connection->textures.reset(); // The last command buffer that uses them releases them
   session.preparations.Release(*session.connection, GetTickCount64());
}

void Release(Session& session)
{
   std::scoped_lock lock(session.mutex);
   session.connection.reset();
   session.outcomes.clear();
   session.refusal = "the device is gone";
}

std::vector<Outcome> TakeOutcomes(Session& session)
{
   std::scoped_lock lock(session.mutex);
   return std::exchange(session.outcomes, {});
}

Submission::Submission(const DeviceDispatch& dispatch, VkQueue queue, std::span<const VkCommandBuffer> command_buffers) : queue(queue)
{
   if (!dispatch.splits || !dispatch.upscalers)
      return;
   for (const VkCommandBuffer command_buffer : command_buffers)
   {
      if (const std::shared_ptr<Tracking::Vulkan::CommandBuffer> found = dispatch.objects->command_buffers.Find(command_buffer))
      {
         for (const std::shared_ptr<const RecordedDraw>& draw : found->upscaled)
            draws.push_back({.draw = draw});
      }
   }
   if (draws.empty())
      return;
   session = draws.front().draw->session;
   lock = std::unique_lock(session->mutex);
   if (!session->IsConnected())
      return;
   Connection& connection = *session->connection;
   if (connection.preparing || connection.creating || connection.releasing) // It's busy, so the output keeps what RecordInputs wrote
      return;
   bool waits_for_queue = connection.copied && connection.queue != queue;
   for (Submitted& submitted : draws)
   {
      // Recorded for a helper or textures that are gone since: what the output was given is shown
      if (submitted.draw->fences != connection.fences || submitted.draw->textures != connection.textures)
         continue;
      submitted.value = ++connection.value;
      const Fences& fences = *submitted.draw->fences;
      submitted.handoff = {.before_signals = {{fences.inputs.handle, submitted.value}},
         .after_waits = {{fences.outputs.handle, submitted.value + 1}},
         .after_signals = {{fences.copied.handle, submitted.value}}};
      // Another queue may still copy the last output
      if (std::exchange(waits_for_queue, false))
         submitted.handoff.before_waits = {{fences.copied.handle, connection.copied}};
   }
}

const Splits::Handoff* Submission::TakeHandoff(VkCommandBuffer part)
{
   if (next == draws.size() || draws[next].draw->part != part)
      return nullptr;
   const Submitted& submitted = draws[next++];
   return submitted.value ? &submitted.handoff : nullptr;
}

void Submission::Finish(VkResult result)
{
   for (const Submitted& submitted : draws)
   {
      if (submitted.value && result == VK_SUCCESS && session->connection)
      {
         session->connection->copied = submitted.value;
         session->connection->queue = queue;
         // It takes one request at a time. One that is lost with the last one ends the queue's waits.
         if (Settle(*session))
         {
            Send(*session, submitted.draw, submitted.value);
            continue;
         }
      }
      AddOutcome(*session, *submitted.draw);
   }
   if (lock)
      lock.unlock();
}

bool Init(State& state, Type type)
{
   state.type = type;
   state.capabilities = {};
   if (!state.session)
      return false;
   std::scoped_lock lock(state.session->mutex);
   if (!state.session->refusal.empty())
      state.capabilities.initialized = true;
   else if (state.session->IsConnected())
      state.capabilities = SR::Bridge::GetCapabilities(*state.session->connection->message, type);
   return state.capabilities.supported;
}

void Deinit(State& state)
{
   state = {.session = state.session};
}

void ReleaseResources(State&) {} // The providers share the session's, see ReleaseTextures

bool UpdateSettings(State& state, VkCommandBuffer, const SettingsData& settings)
{
   state.settings = settings;
   return state.session && state.capabilities.supported;
}

bool Evaluate(State& state, VkCommandBuffer command_buffer, const DrawInputs<Image>& inputs, const DrawParams& params)
{
   const DeviceDispatch* const dispatch = Hooks::Vulkan::FindDeviceCached(command_buffer);
   Tracking::Vulkan::CommandBuffer* const recorded = dispatch ? Tracking::Vulkan::FindCommandBuffer(*dispatch, command_buffer) : nullptr;
   if (!recorded || !HasRequiredInputs(inputs))
      return false;
   if (const std::string error = Splits::GetSplitError(*dispatch, *recorded); !error.empty())
   {
      state.refusal = {std::format("the command buffer can't be split for the 64 bit helper: {}", error)};
      return false;
   }
   if (!HasPipelines(*dispatch))
      return false; // A shader was recompiled: the game's own draw runs meanwhile

   std::shared_ptr<const Textures> textures;
   std::shared_ptr<const Fences> fences;
   {
      std::scoped_lock lock(state.session->mutex);
      if (!state.session->IsConnected() || !state.session->connection->textures || !state.session->connection->prepared)
         return false; // Lost since it was ready
      textures = state.session->connection->textures;
      fences = state.session->connection->fences;
   }

   Hooks::Scope::Guard scope;
   DB::Vulkan::Reference(command_buffer, textures);
   DB::Vulkan::Reference(command_buffer, fences);
   std::vector<VkImage> images;
   for (const Image& image : textures->images)
   {
      if (image)
         images.push_back(image.image);
   }
   // What they had is done with, whoever wrote it last
   Imports::BeginImages(dispatch->functions, command_buffer, images);
   if (!RecordInputs(command_buffer, *textures, inputs, state.settings, params))
   {
      state.refusal = {"its passes couldn't be recorded (see Luma.log)", true};
      return false;
   }
   Imports::GiveImages(dispatch->functions, command_buffer, recorded->queue_family, images);
   if (const std::expected<void, std::string> split = Splits::Split(*dispatch, *recorded); !split)
   {
      state.refusal = {std::format("the command buffer couldn't be split for the 64 bit helper: {}", split.error()), true};
      return false;
   }
   Imports::TakeImages(dispatch->functions, command_buffer, recorded->queue_family, {&textures->images[OUTPUT].image, 1});
   if (!Draw::Vulkan::DispatchCompute(command_buffer,
          {.name = "Super Resolution output",
             .shader = COPY.shader,
             .inputs = {.sources = {&textures->images[OUTPUT], 1}},
             .outputs = {*inputs.output_color},
             .groups = {(state.settings.output_width + 7) / 8, (state.settings.output_height + 7) / 8, 1}}))
   {
      state.refusal = {"its passes couldn't be recorded (see Luma.log)", true};
      return false;
   }
   recorded->upscaled.push_back(std::make_shared<const RecordedDraw>(RecordedDraw{.session = state.session,
      .fences = std::move(fences),
      .textures = std::move(textures),
      .part = Splits::GetRecorded(*recorded),
      .type = state.type,
      .settings = state.settings,
      .params = params,
      .request = state.request}));
   return true;
}

int GetJitterPhases(const State& state)
{
   return state.phases;
}
} // namespace Luma::Effects::SR::Vulkan::SRBridge
#endif
