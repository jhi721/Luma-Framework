#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/SRBridgeSession.hpp"

#include <algorithm>
#include <format>
#include <utility>

#include "Log/Log.hpp"

namespace Luma::Effects::SR::Bridge {
static_assert(TYPE_COUNT == PROVIDERS);

std::string GetFailure(const SettingsData& settings)
{
   return std::format("the 64 bit helper couldn't draw {} (see Luma-Upscaler.log)", FormatSizes(settings));
}

Preparations::Progress Preparations::Poll(Helper& helper, ULONGLONG now)
{
   if (helper.releasing)
   {
      const bool is_gone = WaitForSingleObject(helper.process.Get(), 0) == WAIT_OBJECT_0;
      if (!helper.Receive(0) && !is_gone && now < helper.request_deadline)
         return Progress::Busy;
      helper.releasing = false;
      if (!helper.pending)
         return Progress::Idle;
      Log::Warning("SR bridge: Luma-Upscaler.exe didn't give back its textures");
      return Progress::Lost; // Process::Stop ends it
   }
   if (!helper.preparing)
      return Progress::Idle;
   const size_t type = size_t(helper.preparing->type);
   const std::string_view name = GetTypeName(helper.preparing->type);
   if (helper.Receive(0))
   {
      ends[type] = 0;
      Log::Info("SR bridge: Luma-Upscaler.exe {} {} in {:.1f} s", helper.message->success ? "prepared" : "couldn't prepare", name,
         double(now + PREPARE_TIMEOUT - helper.request_deadline) / 1000.);
      if (helper.message->success)
         helper.prepared = std::exchange(helper.preparing, std::nullopt);
      else
      {
         constexpr size_t MAX_REFUSED = 16; // A game that changes its sizes may never ask for some again
         if (refused.size() == MAX_REFUSED)
            refused.erase(refused.begin());
         refused.push_back(*std::exchange(helper.preparing, std::nullopt));
      }
      return Progress::Idle;
   }
   if (WaitForSingleObject(helper.process.Get(), 0) == WAIT_OBJECT_0)
   {
      Log::Warning("SR bridge: Luma-Upscaler.exe ended while it prepared {} ({})", name, helper.DescribeExit());
      if (++ends[type] >= MAX_ENDS)
         given_up[type] = std::format("Luma-Upscaler.exe ended {} times while it prepared {}, it's tried again at the game's next start", MAX_ENDS, name);
   }
   else if (now >= helper.request_deadline)
   {
      given_up[type] = std::format("Luma-Upscaler.exe took over {} minutes to prepare {}, it's tried again at the game's next start", PREPARE_TIMEOUT / 60000, name);
      Log::Warning("SR bridge: {}", given_up[type]);
      TerminateProcess(helper.process.Get(), ERROR_TIMEOUT);
   }
   else
      return Progress::Busy;
   helper.preparing.reset();
   return Progress::Lost;
}

std::expected<bool, std::string> Preparations::Ask(Helper& helper, const Preparation& wanted, const DrawParams& params, ULONGLONG now)
{
   if (helper.prepared == wanted)
      return true;
   if (const std::string& reason = given_up[size_t(wanted.type)]; !reason.empty())
      return std::unexpected(reason);
   if (const auto found = std::ranges::find(refused, wanted); found != refused.end())
   {
      refused.erase(found);
      return std::unexpected(GetFailure(wanted.settings));
   }
   helper.prepared.reset();
   SetFrame(*helper.message, wanted.type, wanted.settings, params);
   std::ranges::copy(wanted.textures, helper.message->create);
   helper.preparing = wanted;
   helper.has_memory = true;
   helper.request_deadline = now + PREPARE_TIMEOUT;
   helper.Send(Command::Prepare);
   return false;
}

void Preparations::Release(Helper& helper, ULONGLONG now)
{
   helper.prepared.reset();
   std::ranges::fill(helper.message->create, TextureInfo());
   helper.releasing = true;
   helper.has_memory = false;
   helper.request_deadline = now + REPLY_TIMEOUT;
   helper.Send(Command::Create);
}

bool Attempts::CanStart()
{
   if (GetTickCount64() < retry_after)
      return false;
   // Wine can't open a D3D fence of another process: the import hangs or crashes
   if (System::Modules::IsWine())
   {
      Log::Info("SR bridge: DLSS, FSR and XeSS need Windows in a 32-bit game");
      retry_after = ULLONG_MAX;
      return false;
   }
   return true;
}

void Attempts::OnStartFailed()
{
   retry_after = GetTickCount64() + (5000ULL << (std::min<uint32_t>)(failed_starts++, LONGEST_WAIT));
}

void Attempts::OnOtherVersion()
{
   other_version = true;
   retry_after = ULLONG_MAX;
}

void Attempts::OnFrameFailed()
{
   const ULONGLONG backoff = (std::min<ULONGLONG>)(15000, 1000ULL << (std::min<uint32_t>)(failed_frames, LONGEST_WAIT));
   ++failed_frames;
   Log::Warning("SR bridge: frame failed, retrying helper in {} ms", backoff);
   retry_after = GetTickCount64() + backoff;
}

Capabilities GetCapabilities(const Message& message, Type type)
{
   const ProviderInfo& info = message.providers[size_t(type)];
   // Interop runs entirely in the helper, never on the game's device
   return {info.initialized != 0, info.supported != 0, info.automatic != 0, info.minimum, info.version, info.models, false};
}

void SetFrame(Message& message, Type type, const SettingsData& settings, const DrawParams& params)
{
   message.provider = uint32_t(type);
   message.settings = {settings.output_width, settings.output_height, settings.render_width, settings.render_height, settings.dynamic_resolution, settings.hdr,
      settings.inverted_depth, settings.mvs_jittered, settings.auto_exposure, settings.render_preset, settings.firefly_swatter, uint32_t(settings.fsr4_model)};
   message.frame_index = params.frame_index;
   message.frame = {params.render_width, params.render_height, params.jitter_x, params.jitter_y, params.mvs_scale.x, params.mvs_scale.y,
      params.vert_fov, params.near_plane, params.far_plane, params.pre_exposure, params.time_delta, params.reset, params.user_sharpness, params.fsr_velocity_factor, params.debug_view};
}
} // namespace Luma::Effects::SR::Bridge
#endif
