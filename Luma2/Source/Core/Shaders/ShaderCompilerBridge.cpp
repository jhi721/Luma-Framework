#ifndef _WIN64

#include "Shaders/ShaderCompilerBridge.hpp"

#include <algorithm>
#include <atomic>
#include <expected>
#include <format>
#include <memory>
#include <mutex>
#include <random>
#include <utility>

#include <Windows.h>
#include <wrl/wrappers/corewrappers.h>

#include "Log/Log.hpp"
#include "Notifications/NotificationsModule.hpp"
#include "Shaders/ShaderCache.hpp"
#include "Shaders/ShaderCompilerProtocol.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"
#include "Utils/Hash.hpp"
#include "Utils/Json.hpp"

namespace Luma::Shaders::Compiler::Bridge {
// What a preprocessed file was made of, in the cache. Not in an anonymous namespace: glaze can't reflect types with internal linkage.
struct CachedLookup
{
   std::string name; // From a Shaders root
   uint64_t hash = 0; // Of the contents, 0 when no root had it
};

struct CachedInputs
{
   uint64_t source_hash = 0;
   std::vector<CachedLookup> lookups;
};

namespace {
namespace Wrappers = Microsoft::WRL::Wrappers;
using Handle = Wrappers::HandleT<Wrappers::HandleTraits::HANDLETraits>;
using FileHandle = Wrappers::FileHandle;

// In ms. A helper that takes longer hangs: it's closed.
DWORD start_timeout = 60000;
DWORD request_timeout = 60000;
// A request that lost two helpers is what breaks them
constexpr uint32_t MAX_ATTEMPTS = 2;
constexpr uint32_t MAX_STARTS = 3; // Per batch

struct Helper
{
   Handle process;
   Handle job;
   DWORD process_id = 0;
   std::wstring pipe;

   ~Helper()
   {
      if (process.IsValid())
         TerminateProcess(process.Get(), 0); // It holds nothing that needs a clean end
   }
};

struct State
{
   std::mutex mutex; // Held while the helper starts: every other request needs it as well
   uint32_t batches = 0;
   uint32_t starts = 0;
   std::shared_ptr<Helper> helper;
   std::string failure; // The batch gave up on the helper
};

State state;

std::string DescribeExit(DWORD code)
{
   if (code == EXIT_OTHER_VERSION || code == EXIT_UNKNOWN_ARGUMENTS)
      return "Luma-Upscaler.exe is of another Luma version, install it from the same archive as Luma's dll";
   return std::format("Luma-Upscaler.exe stopped at once (exit code {:#x})", code);
}

std::expected<std::shared_ptr<Helper>, std::string> StartHelper()
{
   const std::filesystem::path path = System::Modules::GetSelfDirectory() / HELPER_NAME;
   std::error_code error;
   if (!std::filesystem::is_regular_file(path, error))
      return std::unexpected("Luma-Upscaler.exe is missing next to Luma's dll, 32 bit Vulkan games need it to compile shaders");
   auto helper = std::make_shared<Helper>();
   std::random_device random;
   helper->pipe = std::format(LR"(\\.\pipe\luma-shaders-{}-{:08x}{:08x})", GetCurrentProcessId(), random(), random());
   const Handle ready(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   helper->job.Attach(CreateJobObjectW(nullptr, nullptr));
   JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
   limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
   if (!ready.IsValid() || !helper->job.IsValid() || !SetInformationJobObject(helper->job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
      return std::unexpected(std::format("Luma-Upscaler.exe couldn't be set up (error {})", GetLastError()));
   std::wstring arguments = std::format(L"\"{}\" {} {} {} {} {}", path.native(), HELPER_ARGUMENT, VERSION, GetCurrentProcessId(), uintptr_t(ready.Get()), helper->pipe);
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION info = {};
   if (!CreateProcessW(path.c_str(), arguments.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS, nullptr, path.parent_path().c_str(), &startup, &info))
      return std::unexpected(std::format("Luma-Upscaler.exe couldn't start (error {})", GetLastError()));
   helper->process.Attach(info.hProcess);
   helper->process_id = info.dwProcessId;
   // Goes with the game, even when the game crashes
   if (!AssignProcessToJobObject(helper->job.Get(), helper->process.Get()))
      Log::Warning("Shaders: no job object for Luma-Upscaler.exe (error {})", GetLastError());
   ResumeThread(info.hThread);
   CloseHandle(info.hThread);
   const HANDLE events[] = {helper->process.Get(), ready.Get()};
   switch (WaitForMultipleObjects(2, events, FALSE, start_timeout))
   {
   case WAIT_OBJECT_0 + 1:
      Log::Info("Shaders: compiling SPIR-V in Luma-Upscaler.exe (process {})", helper->process_id);
      return helper;
   case WAIT_OBJECT_0:
   {
      DWORD code = 0;
      GetExitCodeProcess(helper->process.Get(), &code);
      return std::unexpected(DescribeExit(code));
   }
   default: return std::unexpected("Luma-Upscaler.exe didn't answer when it was started");
   }
}

std::expected<std::shared_ptr<Helper>, std::string> GetHelper()
{
   std::scoped_lock lock(state.mutex);
   if (!state.failure.empty())
      return std::unexpected(state.failure);
   if (state.helper && WaitForSingleObject(state.helper->process.Get(), 0) == WAIT_TIMEOUT)
      return state.helper;
   std::expected<std::shared_ptr<Helper>, std::string> started = state.starts++ < MAX_STARTS ? StartHelper() : std::unexpected("Luma-Upscaler.exe stopped while it compiled shaders");
   if (started)
   {
      state.helper = *started;
      return started;
   }
   state.helper.reset();
   state.failure = std::format("{}. The game runs with its own shaders where Luma's aren't in the cache.", started.error());
   Notifications::Post(Notifications::Kind::Error, std::format("Shaders: {}", state.failure));
   return std::unexpected(state.failure);
}

void DropHelper(const std::shared_ptr<Helper>& helper)
{
   TerminateProcess(helper->process.Get(), 0);
   std::scoped_lock lock(state.mutex);
   if (state.helper == helper)
      state.helper.reset();
}

DWORD GetRemaining(ULONGLONG deadline)
{
   const ULONGLONG now = GetTickCount64();
   return now < deadline ? DWORD(deadline - now) : 0;
}

// The whole of `data`. The pipe breaks when the helper dies, so only a hang waits until the deadline.
template <typename Transfer, typename Byte>
bool TransferAll(HANDLE pipe, HANDLE event, std::span<Byte> data, ULONGLONG deadline, Transfer transfer)
{
   while (!data.empty())
   {
      OVERLAPPED overlapped = {.hEvent = event};
      if (!transfer(pipe, data.data(), DWORD(data.size()), nullptr, &overlapped) && GetLastError() != ERROR_IO_PENDING)
         return false;
      const bool finished = WaitForSingleObject(event, GetRemaining(deadline)) == WAIT_OBJECT_0;
      if (!finished)
         CancelIoEx(pipe, &overlapped);
      DWORD size = 0;
      // Waits for the cancelled one too: it writes to the caller's memory until then
      if (!GetOverlappedResult(pipe, &overlapped, &size, TRUE) || !finished || size == 0)
         return false;
      data = data.subspan(size);
   }
   return true;
}

std::optional<Reply> Exchange(const Helper& helper, const std::string& message)
{
   FileHandle pipe;
   while (true)
   {
      pipe.Attach(CreateFileW(helper.pipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr));
      if (pipe.IsValid())
         break;
      // Busy: more threads ask than the helper has. The ones it serves tell when it hangs.
      if (GetLastError() != ERROR_PIPE_BUSY || WaitForSingleObject(helper.process.Get(), 0) != WAIT_TIMEOUT)
         return std::nullopt;
      WaitNamedPipeW(helper.pipe.c_str(), 100);
   }
   const ULONGLONG deadline = GetTickCount64() + request_timeout;
   ULONG server = 0;
   const Handle event(CreateEventW(nullptr, TRUE, FALSE, nullptr));
   if (!event.IsValid() || !GetNamedPipeServerProcessId(pipe.Get(), &server) || server != helper.process_id)
      return std::nullopt;
   const auto write = [&](const void* data, size_t size) {
      return TransferAll(pipe.Get(), event.Get(), std::span(static_cast<const char*>(data), size), deadline, &WriteFile);
   };
   const auto read = [&](void* data, size_t size) {
      return TransferAll(pipe.Get(), event.Get(), std::span(static_cast<char*>(data), size), deadline, &ReadFile);
   };
   const uint32_t message_size = uint32_t(message.size());
   uint32_t reply_size = 0;
   if (!write(&message_size, sizeof(message_size)) || !write(message.data(), message.size()) || !read(&reply_size, sizeof(reply_size)) || reply_size > MAX_MESSAGE_SIZE)
      return std::nullopt;
   std::string reply(reply_size, '\0');
   return read(reply.data(), reply.size()) ? FromMessage<Reply>(reply) : std::nullopt;
}

std::expected<Reply, std::string> Send(const Request& request)
{
   const Batch batch;
   const std::string message = ToMessage(request);
   for (uint32_t attempt = 0; attempt < MAX_ATTEMPTS; attempt++)
   {
      const auto helper = GetHelper();
      if (!helper)
         return std::unexpected(helper.error());
      if (std::optional<Reply> reply = Exchange(**helper, message))
         return std::move(*reply);
      DWORD code = STILL_ACTIVE;
      WaitForSingleObject((*helper)->process.Get(), 50); // The pipe breaks just before the process is gone
      GetExitCodeProcess((*helper)->process.Get(), &code);
      if (code == STILL_ACTIVE)
         Log::Warning("Shaders: Luma-Upscaler.exe doesn't answer for {}, closing it", request.file);
      else
         Log::Warning("Shaders: Luma-Upscaler.exe stopped while it compiled {} (exit code {:#x})", request.file, code);
      DropHelper(*helper);
   }
   return std::unexpected("Luma-Upscaler.exe stopped or hung while it compiled this file");
}

uint64_t GetInputsKey(std::string_view file, std::span<const Define> defines, std::string_view target)
{
   std::string text = std::format("inputs|{}|{}", file, target);
   for (const Define& define : defines)
      text += std::format("|{}={}", define.name, define.value);
   return Cache::GetSourceHash(text);
}

std::filesystem::path FindFile(std::span<const std::filesystem::path> roots, std::string_view name)
{
   return System::Paths::Find(roots, std::filesystem::path(std::u8string(name.begin(), name.end())));
}

void WriteInputs(std::span<const std::filesystem::path> roots, uint64_t key, const Preprocessed& preprocessed)
{
   CachedInputs inputs = {.source_hash = preprocessed.source_hash.value()};
   for (const std::string& name : preprocessed.lookups)
   {
      const std::filesystem::path path = FindFile(roots, name);
      const auto source = std::ranges::find(preprocessed.sources, path, &SourceFile::path);
      if (!path.empty() && source == preprocessed.sources.end())
         return; // Added since the helper looked
      inputs.lookups.push_back({name, path.empty() ? 0 : Utils::Hash::Name(source->text)});
   }
   Cache::WriteInputs(key, Utils::Json::Write(inputs));
}
} // namespace

Batch::Batch()
{
   std::scoped_lock lock(state.mutex);
   state.batches++;
}

Batch::~Batch()
{
   std::scoped_lock lock(state.mutex);
   if (--state.batches != 0)
      return;
   state.helper.reset();
   state.failure.clear();
   state.starts = 0;
}

std::optional<Preprocessed> FindPreprocessed(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target)
{
   const std::optional<std::string> text = Cache::ReadInputs(GetInputsKey(file, defines, target));
   if (!text)
      return std::nullopt;
   const auto inputs = Utils::Json::Read<CachedInputs>(*text);
   if (!inputs || inputs->lookups.empty())
      return std::nullopt;
   Preprocessed preprocessed = {.source_hash = inputs->source_hash};
   for (const CachedLookup& lookup : inputs->lookups)
   {
      const std::filesystem::path path = FindFile(roots, lookup.name);
      if (path.empty() != (lookup.hash == 0))
         return std::nullopt;
      if (path.empty())
         continue;
      const std::optional<std::string> contents = ReadPath(preprocessed.sources, path);
      if (!contents || Utils::Hash::Name(*contents) != lookup.hash)
         return std::nullopt;
   }
   return preprocessed;
}

Preprocessed Preprocess(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target)
{
   if (std::optional<Preprocessed> found = FindPreprocessed(roots, file, defines, target))
      return std::move(*found);
   std::expected<Reply, std::string> reply = Send({
      .operation = Operation::Preprocess,
      .roots = {roots.begin(), roots.end()},
      .file = std::string(file),
      .defines = {defines.begin(), defines.end()},
      .target = std::string(target),
   });
   if (!reply)
      return {.messages = std::move(reply.error()), .failed = true};
   Preprocessed preprocessed = {
      .messages = std::move(reply->messages),
      .failed = reply->failed,
      .sources = std::move(reply->sources),
      .lookups = std::move(reply->lookups),
      .source_hash = reply->source_hash,
   };
   if (!preprocessed.failed)
      WriteInputs(roots, GetInputsKey(file, defines, target), preprocessed);
   return preprocessed;
}

Compiled Compile(std::span<const std::filesystem::path> roots, std::string_view file, std::span<const Define> defines, std::string_view target, std::string_view entry,
   std::vector<SourceFile>& sources)
{
   std::expected<Reply, std::string> reply = Send({
      .operation = Operation::Compile,
      .roots = {roots.begin(), roots.end()},
      .file = std::string(file),
      .defines = {defines.begin(), defines.end()},
      .target = std::string(target),
      .entry = std::string(entry),
      .sources = sources,
   });
   if (!reply)
      return {.messages = std::move(reply.error()), .failed = true};
   sources.insert(sources.end(), std::make_move_iterator(reply->sources.begin()), std::make_move_iterator(reply->sources.end()));
   return {std::move(reply->bytecode), std::move(reply->messages), reply->failed};
}
} // namespace Luma::Shaders::Compiler::Bridge

#endif
