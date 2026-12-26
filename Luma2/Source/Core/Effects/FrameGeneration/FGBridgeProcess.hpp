#pragma once

#include <atomic>
#include <functional>
#include <string>

#include "Effects/FrameGeneration/FGBridgeProtocol.hpp"
#include "System/UpscalerProcess.hpp"

// What the clients of the frame generation helper do alike, whatever the game's graphics API: D3D12BridgeFG.cpp for the D3D11 proxy, VulkanBridgeFG.cpp
namespace Luma::Effects::FG::Bridge {
using System::UpscalerProcess::Handle;

inline constexpr DWORD MAX_HELPER_WAIT_MS = 1000; // For a generated frame

// The helper and the provider's library are next to Luma's dll
bool HasFiles(Type type);

// One that was asked to end is still there: a window that is resized would start the next ones faster than they go
bool IsHelperEnding();

enum class HelperStatus
{
   Starting,
   Ready,
   Refused, // Its provider can't run here. Another may.
   Failed,
};

// The helper's process and what it shares with every client. Those add their textures and fences.
struct Process
{
   Type type = Type::FsrFg;
   Handle process, job, mapping;
   Handle frames; // A semaphore, released for each frame to generate from
   Message* message = nullptr;
   bool ready = false;
   std::atomic<bool> stuck = false; // Set by the watcher: it runs, without an answer
   std::atomic<bool> ended = false; // By the watcher too: its fence tells that before its process does

   Process() = default;
   Process(const Process&) = delete;
   Process& operator=(const Process&) = delete;

   ~Process() { End(); }

   bool IsRunning() const { return WaitForSingleObject(process.Get(), 0) == WAIT_TIMEOUT; }

   // The message, with what is known without the graphics API. False when Windows refuses the memory.
   bool CreateMessage(const LUID& adapter);
   // Once the message is complete. It's ready at a later Poll, as its SDKs take a while to load.
   bool Launch();
   // `capabilities` are the helper's once it's ready. `reason`: why it's refused or failed, for the user.
   HelperStatus Poll(Capabilities& capabilities, std::string& reason);
   // Asks the helper to end, without waiting: the message and its handles go once it's gone. `release` gets the message then, on another thread. It also
   // keeps the handles that the client gave the helper until then.
   void End(std::move_only_function<void(Message&)> release = nullptr);
};
} // namespace Luma::Effects::FG::Bridge
