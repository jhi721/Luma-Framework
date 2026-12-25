#include "Log/Log.hpp"
#include "Log/LogFile.hpp"

#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include <Windows.h>

namespace Luma {
namespace Log {
namespace {
std::mutex mutex;
std::FILE* file = nullptr;
std::filesystem::path file_path;
std::vector<std::string> pending_lines;
bool keeps_lines = true; // Until the file is opened, or can't be

constexpr std::string_view LevelName(Level level)
{
   switch (level)
   {
   case Level::Verbose: return "VERBOSE";
   case Level::Info: return "INFO";
   case Level::Warning: return "WARNING";
   case Level::Error: return "ERROR";
   }
   return "?";
}
} // namespace

void Open(const std::filesystem::path& path)
{
   std::scoped_lock lock(mutex);
   if (file)
      return;
   constexpr int MAX_PROCESSES = 4;
   for (int process = 1; !file && process <= MAX_PROCESSES; process++)
   {
      file_path = path;
      if (process > 1)
         file_path.replace_filename(std::format(L"{}.{}{}", path.stem().wstring(), process, path.extension().wstring()));
      // Not inherited (N): the updaters NGX starts outlive the game, and would keep the next one from opening its log
      file = _wfsopen(file_path.c_str(), L"wN", _SH_DENYWR);
   }
   keeps_lines = false;
   if (!file)
   {
      file_path.clear();
      pending_lines = {};
      return;
   }
   for (const std::string& line : pending_lines)
      std::fputs(line.c_str(), file);
   pending_lines.clear();
   pending_lines.shrink_to_fit();
   std::fflush(file);
}

std::filesystem::path GetPath()
{
   std::scoped_lock lock(mutex);
   return file_path;
}

void Close()
{
   std::scoped_lock lock(mutex);
   if (file)
   {
      std::fclose(file);
      file = nullptr;
      file_path.clear();
   }
}

void Write(Level level, std::string_view message)
{
   if (level < MIN_LEVEL)
      return;
   // Not std::chrono: the time zone database would load a dll, and this can run under the loader lock
   SYSTEMTIME time;
   GetLocalTime(&time);
   const std::string line = std::format("{:02}:{:02}:{:02}.{:03} [{}] [{}] {}\n", time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
      GetCurrentThreadId(), LevelName(level), message);

#if _DEBUG
   OutputDebugStringA(line.c_str());
#endif

   std::scoped_lock lock(mutex);
   if (!file)
   {
      if (keeps_lines)
         pending_lines.push_back(line);
      return;
   }
   std::fputs(line.c_str(), file);
   std::fflush(file);
}
} // namespace Log
} // namespace Luma
