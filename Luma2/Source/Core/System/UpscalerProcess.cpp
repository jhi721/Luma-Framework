#if (defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE) || (defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE)

#include "System/UpscalerProcess.hpp"

#include <algorithm>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "Log/Log.hpp"
#include "System/Modules.hpp"

namespace Luma::System::UpscalerProcess {
namespace {
struct Ending
{
   Handle process, job;
   DWORD timeout_ms = 0;
   std::string caller;
   std::move_only_function<void()> release;
   HMODULE self = nullptr; // A reference to Luma's dll, for as long as this lives
};

std::mutex callers_mutex;
std::vector<std::string> ending_callers; // Of each one that is ending

void Finish(Ending& ending)
{
   const HANDLE process = ending.process.Get();
   const DWORD id = GetProcessId(process);
   if (WaitForSingleObject(process, ending.timeout_ms) != WAIT_TIMEOUT)
      Log::Info("{}: process {} has ended", ending.caller, id);
   else if (TerminateProcess(process, ERROR_TIMEOUT))
   {
      Log::Info("{}: process {} took too long to end and was terminated", ending.caller, id);
      WaitForSingleObject(process, 10'000); // Windows can still take seconds to free what the driver has for it
   }
   else
      Log::Warning("{}: process {} can't be terminated (error {})", ending.caller, id, GetLastError());
   ending.release();
   const std::scoped_lock lock(callers_mutex);
   ending_callers.erase(std::ranges::find(ending_callers, ending.caller));
}
} // namespace

bool Start(std::wstring_view arguments, std::string_view caller, Handle& process, Handle& job)
{
   const std::filesystem::path path = Modules::GetSelfDirectory() / NAME;
   std::wstring command_line = std::format(L"\"{}\" {}", path.native(), arguments);
   STARTUPINFOW startup = {.cb = sizeof(STARTUPINFOW)};
   PROCESS_INFORMATION info = {};
   if (!CreateProcessW(path.c_str(), command_line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, path.parent_path().c_str(), &startup, &info))
   {
      Log::Warning("{}: can't start Luma-Upscaler.exe (error {})", caller, GetLastError());
      return false;
   }
   process.Attach(info.hProcess);
   job.Attach(CreateJobObjectW(nullptr, nullptr));
   JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
   limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
   if (!job.IsValid() || !SetInformationJobObject(job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)) || !AssignProcessToJobObject(job.Get(), process.Get()))
      Log::Warning("{}: no job object for Luma-Upscaler.exe (error {})", caller, GetLastError());
   ResumeThread(info.hThread);
   CloseHandle(info.hThread);
   return true;
}

void End(Handle process, Handle job, DWORD timeout_ms, std::string_view caller, std::move_only_function<void()> release)
{
   if (!process.IsValid())
      return release();
   auto ending = std::make_unique<Ending>(std::move(process), std::move(job), timeout_ms, std::string(caller), std::move(release));
   {
      const std::scoped_lock lock(callers_mutex);
      ending_callers.emplace_back(caller);
   }
   constexpr PTP_SIMPLE_CALLBACK FINISH = [](PTP_CALLBACK_INSTANCE instance, void* context) {
      const std::unique_ptr<Ending> owned(static_cast<Ending*>(context));
      FreeLibraryWhenCallbackReturns(instance, owned->self);
      Finish(*owned);
   };
   // Not SetThreadpoolCallbackLibrary: that takes its reference when the callback starts, and drops a callback whose dll went before
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<const wchar_t*>(&Finish), &ending->self);
   TP_CALLBACK_ENVIRON environment;
   InitializeThreadpoolEnvironment(&environment);
   SetThreadpoolCallbackRunsLong(&environment);
   if (TrySubmitThreadpoolCallback(FINISH, ending.get(), &environment))
      ending.release();
   else
   {
      Finish(*ending);
      FreeLibrary(ending->self); // The caller's own stays
   }
   DestroyThreadpoolEnvironment(&environment);
}

bool IsEnding(std::string_view caller)
{
   const std::scoped_lock lock(callers_mutex);
   return std::ranges::contains(ending_callers, caller);
}
} // namespace Luma::System::UpscalerProcess
#endif
