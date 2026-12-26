#include "Mcp/McpTools.hpp"

#if DEVELOPMENT
#include <algorithm>
#include <charconv>
#include <chrono>
#include <deque>
#include <future>
#include <memory>
#include <mutex>

#include "Trace/Watches.hpp"
#include "Utils/Json.hpp"

namespace Luma {
namespace Mcp {
// In a named namespace: glaze can't reflect types with internal linkage
namespace Replies {
struct Error
{
   bool ok = false;
   std::string error;
};
} // namespace Replies

namespace {
// Mirrored by "TIMEOUT_MS" in "Luma2/Scripts/luma_mcp.py"
constexpr uint32_t DEFAULT_TIMEOUT_MS = 15000;

// Work that needs the render thread (the settings registry), run at the next present. Never held with another lock.
std::mutex jobs_mutex;
std::deque<std::shared_ptr<std::packaged_task<std::string()>>> jobs;

// A tool that spans presents. Its lock is held while it steps: the waiting thread takes it to end it.
struct Stepped
{
   std::mutex mutex;
   std::function<std::optional<std::string>()> step; // Empty once it ended
   std::promise<std::string> answer;
   uint32_t presents = 0; // It stepped at
};

// Guarded by jobs_mutex
std::vector<std::shared_ptr<Stepped>> stepped;

// How often a waiting pipe thread looks at its client
constexpr auto CLIENT_CHECK_INTERVAL = std::chrono::milliseconds(50);

// Whether the answer came before the deadline and while the client is there
bool Wait(const std::future<std::string>& result, uint32_t timeout_ms)
{
   const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
   while (result.wait_until(std::min(deadline, std::chrono::steady_clock::now() + CLIENT_CHECK_INTERVAL)) != std::future_status::ready)
   {
      if (std::chrono::steady_clock::now() >= deadline || IsClientGone())
         return false;
   }
   return true;
}

std::string TimeoutError(uint32_t timeout_ms)
{
   return Error(std::format("timed out after {} ms: the game isn't presenting (minimized, paused or loading)", timeout_ms));
}
} // namespace

std::vector<std::string> GetIgnoredArgs(const Request& request, std::initializer_list<std::string_view> taken)
{
   std::vector<std::string> ignored;
   for (const auto& [key, value] : request.args)
   {
      // The bridge adds a timeout to every call
      if (key != "timeout_ms" && std::ranges::find(taken, key) == taken.end())
         ignored.push_back(key);
   }
   return ignored;
}

uint32_t GetTimeout(const Request& request)
{
   uint32_t timeout = DEFAULT_TIMEOUT_MS;
   if (const auto it = request.args.find("timeout_ms"); it != request.args.end())
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), timeout);
   return std::clamp(timeout, 100u, 600000u);
}

std::string Error(std::string message)
{
   return Utils::Json::Write(Replies::Error{false, std::move(message)});
}

// Waits for the next present to run it
std::string RunOnRenderThread(std::function<std::string()> function, uint32_t timeout_ms)
{
   auto job = std::make_shared<std::packaged_task<std::string()>>(std::move(function));
   std::future<std::string> result = job->get_future();
   {
      std::scoped_lock lock(jobs_mutex);
      jobs.push_back(job);
   }
   if (Wait(result, timeout_ms))
      return result.get();
   {
      std::scoped_lock lock(jobs_mutex);
      std::erase(jobs, job);
   }
   // It may have run meanwhile
   if (result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
      return result.get();
   return TimeoutError(timeout_ms);
}

std::string RunAtPresents(std::function<std::optional<std::string>()> step, uint32_t timeout_ms)
{
   auto job = std::make_shared<Stepped>();
   job->step = std::move(step);
   std::future<std::string> result = job->answer.get_future();
   {
      std::scoped_lock lock(jobs_mutex);
      stepped.push_back(job);
   }
   const bool answered = Wait(result, timeout_ms);
   {
      std::scoped_lock lock(jobs_mutex);
      std::erase(stepped, job);
   }
   // A step that runs now ends first
   std::scoped_lock lock(job->mutex);
   job->step = nullptr;
   if (answered || result.wait_for(std::chrono::milliseconds(0)) == std::future_status::ready)
      return result.get();
   if (job->presents > 1)
      return Error(std::format("timed out after {} ms and {} presents: raise 'timeout_ms', or ask for fewer frames", timeout_ms, job->presents));
   return TimeoutError(timeout_ms);
}

bool GetBool(const Request& request, std::string_view key)
{
   const auto it = request.args.find(key);
   return it != request.args.end() && (it->second == "1" || it->second == "true");
}

uint32_t GetNumber(const Request& request, std::string_view key, uint32_t default_value, uint32_t min, uint32_t max)
{
   uint32_t value = default_value;
   if (const auto it = request.args.find(key); it != request.args.end())
      std::from_chars(it->second.data(), it->second.data() + it->second.size(), value);
   return std::clamp(value, min, max);
}

// "0x12345678" or "12345678"
std::optional<uint32_t> GetHash(const Request& request, std::string_view key)
{
   const auto it = request.args.find(key);
   if (it == request.args.end())
      return std::nullopt;
   std::string_view text = it->second;
   if (text.starts_with("0x") || text.starts_with("0X"))
      text.remove_prefix(2);
   uint32_t hash = 0;
   const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), hash, 16);
   if (error != std::errc() || end != text.data() + text.size())
      return std::nullopt;
   return hash;
}

std::string FormatHash(uint32_t hash)
{
   return std::format("0x{:08X}", hash);
}

void RunPendingJobs()
{
   std::deque<std::shared_ptr<std::packaged_task<std::string()>>> pending;
   std::vector<std::shared_ptr<Stepped>> running;
   {
      std::scoped_lock lock(jobs_mutex);
      pending.swap(jobs);
      running = stepped;
   }
   Trace::Watches::Update();
   for (const auto& job : pending)
      (*job)();
   for (const std::shared_ptr<Stepped>& job : running)
   {
      std::scoped_lock lock(job->mutex);
      if (!job->step)
         continue;
      job->presents++;
      if (std::optional<std::string> answer = job->step())
      {
         job->step = nullptr;
         job->answer.set_value(std::move(*answer));
      }
   }
}
} // namespace Mcp
} // namespace Luma
#endif
