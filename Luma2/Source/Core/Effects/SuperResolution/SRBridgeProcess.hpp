#pragma once

#include <string>
#include <string_view>

#include <Windows.h>

#include "Effects/SuperResolution/SRBridgeProtocol.hpp"
#include "System/UpscalerProcess.hpp"

namespace Luma::Effects::SR::Bridge {
using System::UpscalerProcess::Handle;

inline constexpr std::string_view CALLER = "SR bridge"; // System::UpscalerProcess's

// A game's Luma-Upscaler.exe and the message they share. It knows nothing of the game's graphics API: the clients add their textures and fence.
struct Process
{
   Handle mapping, request, reply, process, job;
   Message* message = nullptr;
   bool pending = false; // A request without its reply
   bool ready = false; // The helper replied to Initialize
   bool other_version = false; // It isn't this Luma's
   ULONGLONG start_deadline = 0;

   Process() = default;
   Process(const Process&) = delete;
   Process& operator=(const Process&) = delete;

   ~Process() { Stop(); }

   // Launches the helper. Its providers take seconds to load, so the game doesn't wait: see PollStart.
   // "fence" is the client's shared one. Without it the helper creates the fences and the textures.
   bool Launch(const LUID& adapter, HANDLE fence);
   // False once the start failed. `ready` tells when it's done.
   bool PollStart();
   // False when the helper is gone or didn't reply in time. What it replied is in the message.
   bool Request(Command command, DWORD timeout);
   // Its two halves, for a client with something to do meanwhile
   bool Send(Command command);
   bool Receive(DWORD timeout);
   // Doesn't wait for its end: System::UpscalerProcess::IsEnding(CALLER) tells when the next may start. One with a request is terminated, the others are
   // asked to leave.
   void Stop();
   // For the log, of a helper that didn't answer
   std::string DescribeExit() const;

private:
   bool Wait(DWORD timeout);
};

// For the log, of a helper that didn't answer: GetExitCodeProcess' code in words
std::string DescribeExitCode(DWORD code);
} // namespace Luma::Effects::SR::Bridge
