#include "DeviceData/DeviceData.hpp"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <utility>

#include <Windows.h>

#include "Common/DeviceTable.hpp"
#include "Hooks/DeviceProxy.hpp"
#include "Resources/LumaCBuffers.hpp"
#include "Resources/ResourceDatabase.hpp"

namespace Luma {
namespace {
int64_t GetQpcFrequency()
{
   static const int64_t FREQUENCY = [] {
      LARGE_INTEGER value = {};
      QueryPerformanceFrequency(&value);
      return value.QuadPart > 0 ? value.QuadPart : 1;
   }();
   return FREQUENCY;
}

int64_t GetQpcNow()
{
   LARGE_INTEGER value = {};
   QueryPerformanceCounter(&value);
   return value.QuadPart;
}

// Better than a fixed 1920x1080 until the swapchain is created.
uint2 GetScreenSize()
{
   return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};
}

void RescaleJitter(Camera& camera, uint2 previous, uint2 current)
{
   // Keep the same projection offset when converting a retained sample to the new render pixels.
   camera.jitter_pixels.x *= float(current.x) / float(std::max(previous.x, 1u));
   camera.jitter_pixels.y *= float(current.y) / float(std::max(previous.y, 1u));
}

DeviceTable<DeviceData> device_table;
std::atomic<uint64_t> last_draw_info_version = 0;
} // namespace

DeviceData::DeviceData(Device device, const Resolutions& resolutions) : device(device), frame{.resolutions = resolutions}, draw_info_version(++last_draw_info_version)
{
}

Resolutions DeviceData::GetResolutions() const
{
   return GetDrawFrameInfo().resolutions;
}

FrameInfo DeviceData::GetFrameInfo() const
{
   const std::shared_lock lock(frame_mutex);
   return frame;
}

FrameInfo DeviceData::GetPresentedFrameInfo() const
{
   const std::shared_lock lock(frame_mutex);
   FrameInfo info = frame;
   if (!presented)
      return info;
   const FrameInfo& tagged = presented->info;
   info.camera = tagged.camera;
   info.timing.time_delta = tagged.timing.time_delta;
   info.resolutions.render = tagged.resolutions.render;
   info.resolutions.previous_render = tagged.resolutions.previous_render;
   info.resolutions.render_range = tagged.resolutions.render_range;
   return info;
}

void DeviceData::SetPresentedFrame(const FrameInfo& tagged, bool at_once)
{
   const std::unique_lock lock(frame_mutex);
   presented = {.info = tagged, .thread = at_once ? GetCurrentThreadId() : 0};
}

DrawFrameInfo DeviceData::GetDrawFrameInfo() const
{
   struct Last
   {
      uint64_t version = 0;
      DrawFrameInfo info;
   };

   // Every draw asks, on every recording thread: each keeps a copy until something changes
   thread_local Last last;
   if (last.version != draw_info_version.load(std::memory_order_acquire))
   {
      const std::shared_lock lock(frame_mutex);
      last = {draw_info_version.load(std::memory_order_relaxed), {frame.resolutions, passes[static_cast<uint32_t>(PassMarker::Sr)]}};
   }
   return last.info;
}

void DeviceData::BumpDrawInfo()
{
   draw_info_version.store(++last_draw_info_version, std::memory_order_release);
}

void DeviceData::SetCamera(const Camera& camera)
{
   const std::unique_lock lock(frame_mutex);
   SetFrameCamera(camera);
}

void DeviceData::SetFrameCamera(const Camera& camera)
{
   frame.camera = camera;
   if (presented && presented->thread == GetCurrentThreadId())
      presented->info.camera = camera;
}

void DeviceData::MarkPass(PassMarker marker)
{
   const std::unique_lock lock(frame_mutex);
   if (!std::exchange(passes[static_cast<uint32_t>(marker)], true))
      BumpDrawInfo();
}

void DeviceData::MarkPass(uint64_t hash)
{
   const std::unique_lock lock(frame_mutex);
   if (!std::ranges::contains(custom_passes, hash))
      custom_passes.push_back(hash);
}

bool DeviceData::HasPass(PassMarker marker) const
{
   const std::shared_lock lock(frame_mutex);
   return passes[static_cast<uint32_t>(marker)];
}

bool DeviceData::HasPass(uint64_t hash) const
{
   const std::shared_lock lock(frame_mutex);
   return std::ranges::contains(custom_passes, hash);
}

void DeviceData::SetOutputResolution(uint2 size)
{
   bool output_changed = false;
   {
      const std::unique_lock lock(frame_mutex);
      Resolutions& resolutions = frame.resolutions;
      output_changed = resolutions.output != size;
      if (!output_changed && resolutions.render == size && resolutions.previous_render == size && resolutions.swapchain == size)
         return;
      if (resolutions.render != size)
         RescaleJitter(frame.camera, resolutions.render, size);
      resolutions = {size, size, size, size, resolutions.display};
      BumpDrawInfo();
      Resources::LumaCBuffers::BumpSettingsStamp();
   }
   if (output_changed)
      Resources::Database::Invalidate(device, Resources::Database::Invalidation::SwapchainResize);
}

void DeviceData::SetSwapchainResolution(uint2 swapchain, uint2 display)
{
   const std::unique_lock lock(frame_mutex);
   Resolutions& resolutions = frame.resolutions;
   if (resolutions.swapchain == swapchain && resolutions.display == display)
      return;
   resolutions.swapchain = swapchain;
   resolutions.display = display;
   BumpDrawInfo();
   Resources::LumaCBuffers::BumpSettingsStamp();
}

void DeviceData::SetRenderResolution(uint2 size, const Camera* camera)
{
   {
      const std::unique_lock lock(frame_mutex);
      Resolutions& resolutions = frame.resolutions;
      if (camera)
         SetFrameCamera(*camera);
      if (resolutions.render == size)
         return;
      if (!camera)
         RescaleJitter(frame.camera, resolutions.render, size);
      resolutions.previous_render = resolutions.render;
      resolutions.render = size;
      BumpDrawInfo();
      Resources::LumaCBuffers::BumpSettingsStamp();
   }
   Resources::Database::Invalidate(device, Resources::Database::Invalidation::RenderResolutionChange);
}

void DeviceData::SetRenderRange(const std::optional<RenderSizeRange>& range)
{
   const std::unique_lock lock(frame_mutex);
   frame.resolutions.render_range = range;
   BumpDrawInfo();
}

void DeviceData::AdvanceFrame()
{
   const int64_t now = GetQpcNow();
   const std::unique_lock lock(frame_mutex);
   frame.timing.frame_index++;
   if (last_present_qpc != 0 && now > last_present_qpc)
   {
      const float delta = float(double(now - last_present_qpc) / double(GetQpcFrequency()));
      frame.timing.time_delta = std::clamp(delta, 1e-4f, 1.f);
   }
   last_present_qpc = now;
   passes.fill(false);
   BumpDrawInfo();
   custom_passes.clear();
   frame.camera.camera_cut = false;
   presented.reset();
}

namespace Devices {
DeviceData* Create(Device device)
{
   return device_table.Emplace(Hooks::DeviceProxy::GetDeviceKey(device), device, DefaultResolutions());
}

void Destroy(Device device)
{
   device_table.Erase(Hooks::DeviceProxy::GetDeviceKey(device));
}

DeviceData* Find(Device device)
{
   return device_table.Find(Hooks::DeviceProxy::GetDeviceKey(device));
}

Resolutions DefaultResolutions()
{
   const uint2 size = GetScreenSize();
   return {size, size, size, size, size};
}
} // namespace Devices
} // namespace Luma
