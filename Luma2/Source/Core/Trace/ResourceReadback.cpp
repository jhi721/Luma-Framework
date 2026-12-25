#include "Trace/ResourceReadback.hpp"

#if DEVELOPMENT
#include <atomic>
#include <format>
#include <mutex>
#include <thread>

namespace Luma {
namespace Trace {
namespace Readback {
namespace {
// A pass not reached in this many presents after its copy was asked for is reported missing
constexpr uint32_t MAX_MISSED_FRAMES = 3;

std::atomic<bool> armed = false;
std::atomic<uint32_t> calls = 0;
std::atomic<bool> copied = false;
// The frame it was armed in is under way: its calls so far weren't counted
std::atomic<bool> counting = false;
// Never held with another lock
std::mutex mutex;
std::shared_ptr<const Target> target;
std::optional<std::expected<std::vector<Result>, std::string>> results;
uint32_t missed = 0;
uint64_t request = 0;
} // namespace

std::expected<std::vector<Result>, std::string> Read(Target requested, std::chrono::steady_clock::time_point deadline, const std::function<bool()>& is_cancelled)
{
   {
      std::scoped_lock lock(mutex);
      if (target)
         return std::unexpected("another readback is running");
      requested.request = ++request;
      target = std::make_shared<const Target>(std::move(requested));
      results.reset();
      missed = 0;
      calls = 0;
      copied = false;
      counting = false;
      armed = true;
   }
   while (true)
   {
      {
         std::scoped_lock lock(mutex);
         if (results)
         {
            std::expected<std::vector<Result>, std::string> finished = std::move(*results);
            results.reset();
            target.reset();
            armed = false;
            return finished;
         }
      }
      if (std::chrono::steady_clock::now() > deadline || (is_cancelled && is_cancelled()))
         break;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
   }
   std::scoped_lock lock(mutex);
   target.reset();
   results.reset();
   armed = false;
   return std::unexpected("timed out: the game isn't presenting (minimized, paused or loading), or the pass's command list wasn't executed");
}

uint64_t GetRequest()
{
   std::scoped_lock lock(mutex);
   return request;
}

bool IsArmed()
{
   return armed.load(std::memory_order_relaxed);
}

std::shared_ptr<const Target> GetTarget()
{
   std::scoped_lock lock(mutex);
   return target;
}

bool CountCall()
{
   const std::shared_ptr<const Target> armed_target = GetTarget();
   // Once copied, later calls of the frame don't count: the next frame's instance would be read again otherwise
   return armed_target && counting && !copied.load(std::memory_order_relaxed) && calls.fetch_add(1, std::memory_order_relaxed) == armed_target->instance;
}

void MarkCopied()
{
   copied = true;
}

void Retry(uint64_t copied_request)
{
   std::scoped_lock lock(mutex);
   if (!target || results || request != copied_request)
      return;
   missed = 0;
   copied = false;
}

void Finish(uint64_t finished_request, std::expected<std::vector<Result>, std::string> finished)
{
   std::scoped_lock lock(mutex);
   if (target && !results && request == finished_request)
      results = std::move(finished);
}

void CompletePending()
{
   calls = 0;
   std::scoped_lock lock(mutex);
   if (!target || results || target->IsPresent() || copied)
      return;
   if (!counting.exchange(true))
      return;
   if (++missed >= MAX_MISSED_FRAMES)
      results = std::unexpected(std::format("the call wasn't reached in {} frames (check \"instance\")", MAX_MISSED_FRAMES));
}

std::string DescribeOverBudget(uint64_t bytes, uint64_t bytes_left)
{
   return std::format("its {} MB are more than the {} MB left for the reads of this call: read it on its own", bytes >> 20, bytes_left >> 20);
}

std::string_view GetName(ViewKind view)
{
   switch (view)
   {
   case ViewKind::RenderTarget: return "rtv";
   case ViewKind::ShaderResource: return "srv";
   case ViewKind::UnorderedAccess: return "uav";
   case ViewKind::Depth: return "depth";
   case ViewKind::Stencil: return "stencil";
   case ViewKind::ConstantBuffer: return "cb";
   case ViewKind::Registered: return "registered";
   default: return "swapchain";
   }
}

std::optional<ViewKind> ParseViewKind(std::string_view name)
{
   for (const ViewKind view : {ViewKind::RenderTarget, ViewKind::ShaderResource, ViewKind::UnorderedAccess, ViewKind::Depth, ViewKind::Stencil, ViewKind::Swapchain,
           ViewKind::ConstantBuffer})
   {
      if (GetName(view) == name)
         return view;
   }
   return std::nullopt;
}
} // namespace Readback
} // namespace Trace
} // namespace Luma
#endif
