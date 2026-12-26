#if defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE

#include "Effects/FrameGeneration/FGBridgeProcess.hpp"

#include <algorithm>
#include <climits>
#include <cstring>
#include <filesystem>
#include <format>
#include <utility>

#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

namespace Luma::Effects::FG::Bridge {
namespace {
constexpr std::string_view CALLER = "FG bridge";

bool HasFile(const std::filesystem::path& path)
{
   std::error_code error;
   return std::filesystem::is_regular_file(path, error);
}
} // namespace

bool HasFiles(Type type)
{
   if (!HasFile(System::Modules::GetSelfDirectory() / System::UpscalerProcess::NAME))
      return false;
   if (type == Type::DlssG)
      return HasFile(System::Paths::GetRuntimeDirectory(L"Streamline", L"nvngx_dlssg.dll", L"Streamline") / L"nvngx_dlssg.dll");
   constexpr std::wstring_view FSR_DLL = L"amd_fidelityfx_framegeneration_dx12.dll";
   return type == Type::FsrFg && HasFile(System::Paths::GetRuntimeDirectory(L"FidelityFXFG", FSR_DLL, L"FidelityFXFG") / FSR_DLL);
}

bool IsHelperEnding()
{
   return System::UpscalerProcess::IsEnding(CALLER);
}

bool Process::CreateMessage(const LUID& adapter)
{
   mapping.Attach(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Message), nullptr));
   frames.Attach(CreateSemaphoreW(nullptr, 0, LONG_MAX, nullptr));
   if (mapping.IsValid())
      message = static_cast<Message*>(MapViewOfFile(mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Message)));
   if (!message || !frames.IsValid())
      return false;
   message->version = VERSION;
   message->type = type;
   message->luid_low = adapter.LowPart;
   message->luid_high = adapter.HighPart;
   message->frames = uintptr_t(frames.Get());
   return true;
}

bool Process::Launch()
{
   return System::UpscalerProcess::Start(std::format(L"{} {} {}", HELPER_ARGUMENT, GetCurrentProcessId(), uintptr_t(mapping.Get())), CALLER, process, job);
}

HelperStatus Process::Poll(Capabilities& capabilities, std::string& reason)
{
   if (ready)
   {
      if (IsRunning() && !stuck && !ended)
         return HelperStatus::Ready;
      reason = stuck ? "its helper doesn't answer, see Luma-FrameGeneration.log next to the game's executable" : "its helper stopped, see Luma-FrameGeneration.log next to the game's executable";
      return HelperStatus::Failed;
   }
   const HelperState reply = message->state.load(std::memory_order_acquire);
   if (reply == HelperState::Ready)
   {
      ready = true;
      const char* const name = message->version_name;
      capabilities.version = std::string(name, strnlen(name, sizeof(message->version_name)));
      capabilities.max_generated_frames = std::clamp(message->max_generated, 1u, MAX_GENERATED);
      Log::Info("FG bridge: the helper is ready ({}), up to {}x", capabilities.version, capabilities.max_generated_frames + 1);
      return HelperStatus::Ready;
   }
   if (reply == HelperState::WrongVersion)
   {
      reason = std::format("Luma-Upscaler.exe is of another Luma version (protocol {}, this one needs {}), install both from the same archive", message->helper_version, VERSION);
      return HelperStatus::Failed;
   }
   if (reply == HelperState::Starting && IsRunning())
      return HelperStatus::Starting;
   if (reply == HelperState::Starting && message->helper_version == 0)
   {
      DWORD code = 0;
      GetExitCodeProcess(process.Get(), &code);
      reason = std::format("Luma-Upscaler.exe has no frame generation or stopped at once (exit code {}), install it from the same archive as Luma's dll", code);
      return HelperStatus::Failed;
   }
   reason = std::format("{} refused to start, see Luma-FrameGeneration.log next to the game's executable", GetTypeName(type));
   return HelperStatus::Refused;
}

void Process::End(std::move_only_function<void(Message&)> release)
{
   if (!message)
      return;
   if (process.IsValid())
   {
      Log::Info("FG bridge: asks its helper (process {}) to end{}", GetProcessId(process.Get()), stuck ? ", which doesn't answer" : "");
      message->stop = 1;
      ReleaseSemaphore(frames.Get(), 1, nullptr);
   }
   System::UpscalerProcess::End(std::move(process), std::move(job), 500, CALLER,
      [shared = std::exchange(message, nullptr), mapping = std::move(mapping), frames = std::move(frames), release = std::move(release)]() mutable {
         if (release)
            release(*shared);
         UnmapViewOfFile(shared);
      });
}
} // namespace Luma::Effects::FG::Bridge
#endif
