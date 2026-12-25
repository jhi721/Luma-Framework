#pragma once

#include <cstdint>
#include <memory>

#include <Windows.h>

#include "Effects/SuperResolution/SRBridgeProcess.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

// What the bridge's clients do alike, whatever the game's graphics API
namespace Luma::Effects::SR::Bridge {
// When the helper may be launched again after it failed
class Attempts
{
public:
   // Says in the log when it never may
   bool CanStart();
   // Each one after another waits longer, until the helper is ready
   void OnStartFailed();

   void OnStarted() { failed_starts = 0; }

   // Never again: it stays another version
   void OnOtherVersion();

   // Each one after another waits longer, until a frame succeeds
   void OnFrameFailed();

   void OnFrame() { failed_frames = 0; }

   bool IsOtherVersion() const { return other_version; }

private:
   ULONGLONG retry_after = 0;
   uint32_t failed_starts = 0;
   uint32_t failed_frames = 0;
   bool other_version = false;
};

// A device's helper, over its losses. `Connection` is the client's Process. The clients serialize the calls.
template <typename Connection>
struct HelperSession
{
   std::unique_ptr<Connection> connection;
   Attempts attempts;

   // Never waits: launches the helper with `start`, which is false when it can't, then finds it ready at a later call. True once it is.
   template <typename Start>
   bool Connect(Start&& start)
   {
      if (connection && !connection->ready)
      {
         if (connection->PollStart())
         {
            if (connection->ready)
               attempts.OnStarted();
            return connection->ready;
         }
         if (connection->other_version)
            attempts.OnOtherVersion();
         else
            attempts.OnStartFailed();
      }
      connection.reset();
      if (!attempts.CanStart())
         return false;
      auto next = std::make_unique<Connection>();
      if (start(*next))
         connection = std::move(next);
      else
         attempts.OnStartFailed();
      return false;
   }

   // It's ready and running
   bool IsConnected() const { return connection && connection->ready && WaitForSingleObject(connection->process.Get(), 0) == WAIT_TIMEOUT; }

   // The helper didn't do a frame: it ends
   void DropFailed()
   {
      connection.reset();
      attempts.OnFrameFailed();
   }
};

// As a ready helper has said
Capabilities GetCapabilities(const Message& message, Type type);
// All of a frame's request but the textures and the fence's value
void SetFrame(Message& message, Type type, const SettingsData& settings, const DrawParams& params);
} // namespace Luma::Effects::SR::Bridge
