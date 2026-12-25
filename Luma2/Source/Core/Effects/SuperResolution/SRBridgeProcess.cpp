#if defined(LUMA_USE_SR_BRIDGE) && LUMA_USE_SR_BRIDGE

#include "Effects/SuperResolution/SRBridgeProcess.hpp"

#include <format>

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

   if (!System::UpscalerProcess::Start(std::format(L"{} {} {} {}", GetCurrentProcessId(), uintptr_t(mapping.Get()), uintptr_t(request.Get()), uintptr_t(reply.Get())), "SR bridge", process, job))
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
   if (process.IsValid())
   {
      // One that still has a request wouldn't look at another
      const bool leaves = !pending;
      if (leaves)
      {
         message->command = Command::Shutdown;
         SetEvent(request.Get());
      }
      if (WaitForSingleObject(process.Get(), leaves ? 1000 : 0) == WAIT_TIMEOUT)
         TerminateProcess(process.Get(), ERROR_TIMEOUT);
      process.Close();
   }
   if (message)
      UnmapViewOfFile(message);
   message = nullptr;
}

bool Process::Wait(DWORD timeout)
{
   const HANDLE events[] = {process.Get(), reply.Get()};
   return WaitForMultipleObjects(2, events, FALSE, timeout) == WAIT_OBJECT_0 + 1;
}
} // namespace Luma::Effects::SR::Bridge
#endif
