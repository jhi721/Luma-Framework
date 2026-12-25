// Two processes of one folder, a game's launcher and the game, each keep a log. Run.cmd builds it. Exit code: the failures.

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>

#include <Windows.h>

#include "Log/Log.hpp"
#include "Log/LogFile.hpp"

using namespace Luma;

namespace {
int failures = 0;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

bool Contains(const std::filesystem::path& path, std::string_view text)
{
   std::ifstream file(path);
   return std::string(std::istreambuf_iterator<char>(file), {}).contains(text);
}

// This program again, until it ends
void RunOther(const std::filesystem::path& log)
{
   wchar_t program[MAX_PATH];
   GetModuleFileNameW(nullptr, program, MAX_PATH);
   std::wstring command = L"\"" + std::wstring(program) + L"\" \"" + log.wstring() + L"\"";
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION process = {};
   if (!CreateProcessW(program, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process))
      return;
   WaitForSingleObject(process.hProcess, 10000);
   CloseHandle(process.hThread);
   CloseHandle(process.hProcess);
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
   if (argc == 2)
   {
      Log::Info("the second's early line");
      Log::Open(argv[1]);
      Log::Info("the second's late line");
      Log::Close();
      return 0;
   }
   const std::filesystem::path folder = std::filesystem::current_path() / L"Logs";
   std::filesystem::remove_all(folder);
   std::filesystem::create_directories(folder);
   const std::filesystem::path log = folder / L"Luma.log", second = folder / L"Luma.2.log";

   Log::Info("the first's early line");
   Log::Open(log);
   Check(Log::GetPath() == log, "the first has the log's own name");
   RunOther(log);
   Log::Info("the first's late line");
   Check(Contains(log, "the first's early line") && Contains(log, "the first's late line"), "the first keeps its lines");
   Check(!Contains(log, "the second's"), "and has none of the second's");
   Check(Contains(second, "the second's early line") && Contains(second, "the second's late line"), "the second has a log of its own");
   Log::Close();
   RunOther(log);
   Check(Contains(log, "the second's early line") && !Contains(log, "the first's"), "alone, it has the log's own name");
   return failures;
}
