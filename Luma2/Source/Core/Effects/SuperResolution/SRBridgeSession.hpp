#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <Windows.h>

#include "Effects/SuperResolution/SRBridgeProcess.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"

// What the bridge's clients do alike, whatever the game's graphics API
namespace Luma::Effects::SR::Bridge {
// Of a draw, until the helper is ended. Everything slow is done by a Prepare before. DXVK 3.2 and later gives the device up when a queue takes
// 5 seconds (DxvkSubmissionQueue's m_submissionTimeout), and the game ends.
inline constexpr DWORD REPLY_TIMEOUT = 4000;
inline constexpr ULONGLONG PREPARE_TIMEOUT = 120000;

// What a provider is made for. Another draw than that needs another Prepare.
struct Preparation
{
   Type type = Type::None;
   SettingsData settings;
   std::array<TextureInfo, TEXTURES> textures;

   bool operator==(const Preparation&) const = default;
};

// The clients' Process
struct Helper : Process
{
   std::optional<Preparation> preparing; // Its request: nothing else can be asked meanwhile
   std::optional<Preparation> prepared;
   ULONGLONG prepare_deadline = 0;
};

// The providers' Prepare requests of a device, over the helpers it loses. No call waits.
class Preparations
{
public:
   enum class Progress
   {
      Idle,
      Busy,
      Lost // The helper ended, or was ended for taking too long
   };

   // Takes the reply once it's there
   Progress Poll(Helper& helper, ULONGLONG now);
   // Of an idle helper without another request. True once it can draw, false while it's prepared, or why it can't.
   std::expected<bool, std::string> Ask(Helper& helper, const Preparation& wanted, const DrawParams& params, ULONGLONG now);

private:
   static constexpr uint32_t MAX_ENDS = 3;

   std::array<uint32_t, TYPE_COUNT> ends = {}; // Of the helper while it prepared the provider, one after another
   std::array<std::string, TYPE_COUNT> given_up; // Until the game's next start, and why
   std::vector<Preparation> refused; // Until each is told, when it's asked for again: a game may alternate between draws
};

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
   Preparations preparations;

   // False while the helper prepares a provider, which any other request has to wait for, and once it was lost with that
   bool IsIdle()
   {
      if (!connection)
         return false;
      const Preparations::Progress progress = preparations.Poll(*connection, GetTickCount64());
      if (progress == Preparations::Progress::Lost)
         DropFailed();
      return progress == Preparations::Progress::Idle;
   }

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
