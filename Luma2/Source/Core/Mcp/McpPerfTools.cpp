#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "DeviceData/DeviceData.hpp"
#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Shaders/ShadersModule.hpp"
#include "Trace/GpuTimer.hpp"
#include "Utils/Json.hpp"

namespace Luma {
namespace Mcp {
// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
struct FrameTimes
{
   size_t frames = 0;
   std::optional<double> median;
   std::optional<double> p95;
   std::optional<double> min;
   std::optional<double> max;
};

struct Perf
{
   bool ok = true;
   FrameTimes cpu_frame_ms; // Present to present
   FrameTimes gpu_frame_ms; // Between timestamps at the same presents: read a few frames late, so a few less of them
   uint32_t disjoint = 0;
   uint32_t settle = 0;
   std::optional<std::array<uint32_t, 2>> render_resolution;
   std::optional<std::array<uint32_t, 2>> output_resolution;
   std::string sr_type;
   std::vector<std::string> ignored_args;
};

struct WaitFrames
{
   bool ok = true;
   uint32_t frames = 0;
   uint64_t frame_index = 0;
   std::vector<std::string> ignored_args;
};
} // namespace Replies

namespace {
Replies::FrameTimes GetFrameTimes(std::vector<double> values)
{
   Replies::FrameTimes times = {.frames = values.size()};
   if (values.empty())
      return times;
   std::ranges::sort(values);
   times.median = values[values.size() / 2];
   times.p95 = values[values.size() * 95 / 100];
   times.min = values.front();
   times.max = values.back();
   return times;
}
} // namespace

namespace Tools {
// Lets a changed value settle (history resets, targets rebuilt) before the bridge reads back again
std::string WaitFrames(const Request& request)
{
   const uint32_t frames = GetNumber(request, "frames", 1, 1, 600);
   uint32_t waited = 0;
   return RunAtPresents(
      [&]() -> std::optional<std::string> {
         if (++waited < frames)
            return std::nullopt;
         return Utils::Json::Write(Replies::WaitFrames{.frames = waited, .frame_index = Shaders::GetFrame(), .ignored_args = GetIgnoredArgs(request, {"frames"})});
      },
      GetTimeout(request));
}

// Frame times over a window. A frame cap or vsync lowers the GPU clocks and bounds both.
std::string Perf(const Request& request)
{
   const uint32_t frames = GetNumber(request, "frames", 120, 10, 3600);
   const uint32_t settle = GetNumber(request, "settle", 30, 0, 600);
   uint32_t presents = 0;
   std::chrono::steady_clock::time_point last_present;
   std::vector<double> cpu_frame_ms;
   const std::string answer = RunAtPresents(
      [&]() -> std::optional<std::string> {
         const auto present = std::chrono::steady_clock::now();
         // The first frame has no previous present
         if (presents > settle)
            cpu_frame_ms.push_back(std::chrono::duration<double, std::milli>(present - last_present).count());
         else if (presents == settle)
            Trace::GpuTimer::Start();
         last_present = present;
         presents++;
         if (cpu_frame_ms.size() < frames)
            return std::nullopt;
         const Trace::GpuTimer::Frames gpu = Trace::GpuTimer::GetFrames();
         Replies::Perf reply = {.cpu_frame_ms = GetFrameTimes(std::move(cpu_frame_ms)), .gpu_frame_ms = GetFrameTimes(gpu.milliseconds), .disjoint = gpu.disjoint, .settle = settle};
         if (const DeviceData* device_data = Devices::Find(gpu.device))
         {
            const Resolutions resolutions = device_data->GetResolutions();
            reply.render_resolution = {resolutions.render.x, resolutions.render.y};
            reply.output_resolution = {resolutions.output.x, resolutions.output.y};
         }
         reply.sr_type = std::string(Effects::SR::GetTypeName(Effects::SR::GetRuntimeInfo().active_provider));
         reply.ignored_args = GetIgnoredArgs(request, {"frames", "settle"});
         return Utils::Json::Write(reply);
      },
      GetTimeout(request));
   Trace::GpuTimer::Stop();
   return answer;
}
} // namespace Tools
} // namespace Mcp
} // namespace Luma
#endif
