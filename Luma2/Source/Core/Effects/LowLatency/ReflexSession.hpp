#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

#include "Effects/LowLatency/LowLatency.hpp"

namespace Luma {
namespace Effects {
namespace LowLatency {
// The states after Running are final for the device, Unsupported on Vulkan for the swapchain
enum class ReflexState : uint8_t
{
   Inactive,
   Running,
   Unsupported, // Not an NVIDIA GPU or driver
   Other, // The game or another tool (Display Commander) already runs Reflex
   // NVIDIA Smooth Motion (the driver's frame generation) is on: it turns on the driver's low latency mode itself, and Luma's Reflex on
   // top gained nothing in a test
   SmoothMotion,
};

constexpr bool IsFinal(ReflexState state)
{
   return state > ReflexState::Running;
}

enum class ReflexMarker : uint8_t
{
   SimulationStart,
   SimulationEnd,
   RenderSubmitStart,
   RenderSubmitEnd,
   PresentStart,
   PresentEnd,
   LatencyPing,
};

struct ReflexSleepStatus
{
   bool low_latency = false;
   bool game_sleep = false; // The driver saw a sleep call lately
};

// One of the driver's last frames, whoever set its markers
struct ReflexFrameReport
{
   uint64_t frame_id = 0;
   double latency_ms = 0.0; // Simulation start to the GPU's end of the frame, 0 if unknown
   double gpu_ms = 0.0;
};

// The driver, for one device (NvapiReflex.hpp), or a test's
class ReflexBackend
{
public:
   virtual ~ReflexBackend() = default;

   // Empty when Reflex doesn't work here
   virtual std::optional<ReflexSleepStatus> GetSleepStatus() = 0;
   virtual bool SetMode(Mode mode) = 0;
   virtual void Sleep() = 0;
   virtual void Mark(ReflexMarker marker, uint64_t frame_id) = 0;
   virtual std::vector<ReflexFrameReport> GetReports() = 0;
   virtual bool HasSmoothMotion() = 0;
   // Counts the sleep calls that aren't Luma's from here on. False if they can't be seen.
   virtual bool WatchOtherSleeps() = 0;
   virtual uint32_t GetOtherSleeps() = 0;
   // PC Latency stats (FrameView, the NVIDIA App overlay), only while Luma marks the frames
   virtual void StartStats() = 0;
   virtual void StopStats() = 0;
   virtual bool TakePing() = 0;
};

// NVIDIA Reflex at present, for games without their own: the sleep right after the game's present returns, where most engines start
// simulating the next frame, keeps the render queue empty when GPU bound. The markers only approximate the game's frame (simulation
// and render submission span the whole CPU frame), so the driver isn't told to optimize with them.
class ReflexSession
{
public:
   // Luma's frame IDs start far from a game's own (which count from about 0), so a latency report of another frame ID means the game or
   // a tool started its own Reflex later (turned on from a menu)
   static constexpr uint64_t FIRST_FRAME_ID = 1ull << 40;
   // The driver reports another caller's sleep only a few presents after it started, so Luma watches this many before taking over
   static constexpr uint32_t DETECTION_PRESENTS = 60;
   // Presents between the checks for another owner
   static constexpr uint32_t CHECK_INTERVAL = 30;
   // The driver's sleep mode off (or no sleep seen) this long while Luma's is on means another owner: longer than its status lag (~340
   // presents without markers) plus Display Commander's 500 frame delay before it passes Luma's mode on
   static constexpr uint32_t OWNER_PRESENTS = 600;

   // `marks_when_off`: frames are marked, without the sleep, with the mode off too, to compare their latency
   ReflexSession(ReflexBackend& backend, bool marks_when_off);
   ~ReflexSession();
   ReflexSession(const ReflexSession&) = delete;
   ReflexSession& operator=(const ReflexSession&) = delete;

   // Right before the game's present. `game_frame` is the one StartGameFrame returned for the frame it shows, none for one that FinishPresent started.
   void BeginPresent(std::optional<uint64_t> game_frame = std::nullopt);
   // After it returned: the frame ends, and the next one starts after the sleep
   void FinishPresent(Mode mode);
   // The first half of it, when the game's call starts the next frame. Returns whether that one sleeps or has markers.
   bool EndFrame(Mode mode);
   // The other half, on the game's thread meanwhile: the sleep and the simulation start. Returns the frame's ID, 0 without markers.
   uint64_t StartGameFrame();
   // Luma's frame generation or its D3D12 proxy handled the presents until now: it slept and marked the frames itself, which isn't
   // another owner, and set the driver's mode over Luma's
   void Restart();
   // The backend has another swapchain: Reflex can work on it when it didn't on the last one, and the other way round. Vulkan only.
   void Retarget();
   // Another system of Luma's takes over the presents
   void Pause();

   ReflexState GetState() const { return state; }

   // Another tool keeps the driver's mode off while Luma's is on. The sleep goes on: it can't add a second wait then, and ReLimiter waits
   // inside it.
   bool IsOverridden() const { return overridden; }

   // Why the state became Other, null otherwise
   const char* GetOtherReason() const { return other_reason; }

private:
   void Detect();
   bool HasOtherFrames();
   // False when the sleep mode belongs to someone else, or doesn't work
   bool ApplyMode(Mode mode);
   bool CheckOwner();
   bool CheckFrame(Mode mode);
   void SetOther(const char* reason);
   void StopStats();

   ReflexBackend& backend;
   const bool marks_when_off;
   ReflexState state = ReflexState::Inactive;
   Mode applied_mode = Mode::Off;
   uint64_t frame_id = FIRST_FRAME_ID; // The presented one
   std::atomic<uint64_t> started_frame_id = FIRST_FRAME_ID; // The last one, whoever started it
   std::atomic<std::optional<Mode>> next_mode = {}; // For StartGameFrame. Empty: it does nothing.
   uint64_t known_frame_id = 0; // The last one frame generation marked, see Restart
   uint32_t presents = 0; // Watched for another owner, up to DETECTION_PRESENTS
   uint32_t mode_presents = 0; // Since Luma last set the mode, or since the driver last agreed with it
   uint32_t other_sleeps_seen = 0; // When this device started watching
   bool watches_sleeps = false;
   bool has_markers = false; // The frame `frame_id` has Luma's
   bool marks_submit = false; // At its present: the game's thread only marks its simulation's start
   bool has_stats = false;
   bool overridden = false;
   const char* other_reason = nullptr;
};
} // namespace LowLatency
} // namespace Effects
} // namespace Luma
