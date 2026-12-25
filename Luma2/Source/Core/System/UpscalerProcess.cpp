#if (defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE) || (defined(LUMA_USE_FG_BRIDGE) && LUMA_USE_FG_BRIDGE)

#include "System/UpscalerProcess.hpp"

#include <filesystem>
#include <format>

#include "Log/Log.hpp"
#include "System/Modules.hpp"

namespace Luma::System::UpscalerProcess {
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
} // namespace Luma::System::UpscalerProcess
#endif
