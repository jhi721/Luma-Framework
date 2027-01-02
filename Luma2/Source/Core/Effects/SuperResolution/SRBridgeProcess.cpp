#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/SRBridgeProcess.hpp"

#include <format>
#include <string_view>
#include <utility>

#include "Log/Log.hpp"

namespace Luma::Effects::SR::Bridge {
bool Process::Launch(const LUID& adapter, HANDLE fence)
{
   mapping.Attach(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Message), nullptr));
   request.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
   reply.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
   if (!mapping.IsValid() || !request.IsValid() || !reply.IsValid())
      return false;
   message = static_cast<Message*>(MapViewOfFile(mapping.Get(), FILE_MAP_WRITE, 0, 0, sizeof(Message)));
   if (!message)
      return false;
   *message = {.version = VERSION, .command = Command::Initialize, .luid_low = adapter.LowPart, .luid_high = adapter.HighPart, .fence = uintptr_t(fence)};

   if (!System::UpscalerProcess::Start(std::format(L"{} {} {} {}", GetCurrentProcessId(), uintptr_t(mapping.Get()), uintptr_t(request.Get()), uintptr_t(reply.Get())), CALLER, process, job))
      return false;
   pending = true;
   start_deadline = GetTickCount64() + 30000;
   return true;
}

bool Process::PollStart()
{
   if (Wait(0))
   {
      pending = false;
      ready = message->success != 0;
      if (ready)
      {
         Log::Info("SR bridge: Luma-Upscaler.exe is ready");
         return true;
      }
   }
   else if (WaitForSingleObject(process.Get(), 0) == WAIT_TIMEOUT && GetTickCount64() < start_deadline)
      return true;
   DWORD code = STILL_ACTIVE;
   GetExitCodeProcess(process.Get(), &code);
   other_version = code == EXIT_OTHER_VERSION;
   if (other_version)
      Log::Warning("SR bridge: Luma-Upscaler.exe is of another Luma version, install both from the same archive");
   else
      Log::Warning("SR bridge: failed to initialize Luma-Upscaler.exe (process status {:#x})", code);
   return false;
}

bool Process::Request(Command command, DWORD timeout)
{
   return Send(command) && Receive(timeout);
}

bool Process::Send(Command command)
{
   message->command = command;
   message->success = 0;
   pending = true;
   return SetEvent(request.Get());
}

bool Process::Receive(DWORD timeout)
{
   if (!Wait(timeout))
      return false;
   pending = false;
   return true;
}

void Process::Stop()
{
   if (!message)
      return;
   DWORD timeout = 1000;
   if (process.IsValid() && pending)
   {
      // It wouldn't look at another request. Here and not by the timeout: it may be terminated already, which can't be done twice.
      TerminateProcess(process.Get(), ERROR_TIMEOUT);
      timeout = 10'000; // The driver can take seconds to let it go
   }
   else if (process.IsValid())
   {
      message->command = Command::Shutdown;
      SetEvent(request.Get());
   }
   System::UpscalerProcess::End(std::move(process), std::move(job), timeout, CALLER,
      [shared = std::exchange(message, nullptr), mapping = std::move(mapping), request = std::move(request), reply = std::move(reply)] { UnmapViewOfFile(shared); });
}

bool Process::Wait(DWORD timeout)
{
   const HANDLE events[] = {process.Get(), reply.Get()};
   return WaitForMultipleObjects(2, events, FALSE, timeout) == WAIT_OBJECT_0 + 1;
}

std::string Process::DescribeExit() const
{
   DWORD code = 0;
   GetExitCodeProcess(process.Get(), &code);
   return DescribeExitCode(code);
}

std::string DescribeExitCode(DWORD code)
{
   std::string_view reason;
   switch (code)
   {
   case STILL_ACTIVE: return "it's still running";
   case ERROR_TIMEOUT: reason = ", it took too long"; break;
   case EXIT_DEVICE_LOST: reason = ", its device was lost"; break;
   case EXIT_BAD_DRAW: reason = ", it couldn't do the draw"; break;
   }
   return std::format("process status {:#x}{}", code, reason);
}
} // namespace Luma::Effects::SR::Bridge
#endif
