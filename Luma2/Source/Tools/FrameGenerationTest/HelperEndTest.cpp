// The end of a 32 bit game's 64 bit helper (System/UpscalerProcess, FGBridgeProcess), with one that never leaves by itself: the game's thread doesn't wait
// for it, and it's gone whether the game goes on, unloads Luma or exits meanwhile. Built three times: the test, its Luma.dll and its Luma-Upscaler.exe.
#include <cstdio>
#include <string>

#include <Windows.h>

#if defined(TEST_HELPER)
int main()
{
   Sleep(60'000);
}

#elif defined(TEST_LUMA)
#include "Effects/FrameGeneration/FGBridgeProcess.hpp"
#include "Log/Log.hpp"
#include "System/Modules.hpp"
#include "System/Paths.hpp"

using namespace Luma;

namespace {
HMODULE self = nullptr;
}

void Log::Write(Level, std::string_view) {}

std::filesystem::path System::Modules::GetSelfDirectory()
{
   std::wstring path(MAX_PATH, L'\0');
   path.resize(GetModuleFileNameW(self, path.data(), DWORD(path.size())));
   return std::filesystem::path(path).parent_path();
}

std::filesystem::path System::Paths::GetRuntimeDirectory(std::wstring_view, std::wstring_view, std::wstring_view)
{
   return {};
}

// The helper's process id, 0 when it doesn't start. `released` is set when what it uses goes.
extern "C" __declspec(dllexport) DWORD TestStartAndEnd(HANDLE released)
{
   auto* const helper = new Effects::FG::Bridge::Process;
   if (!helper->CreateMessage({}) || !helper->Launch())
      return 0;
   const DWORD id = GetProcessId(helper->process.Get());
   helper->End([released](Effects::FG::Bridge::Message& message) {
      if (message.stop)
         SetEvent(released);
   });
   delete helper;
   return id;
}

// Whether one of frame generation's (1) or of the upscalers' (2) is still ending
extern "C" __declspec(dllexport) DWORD TestGetEnding()
{
   return (Effects::FG::Bridge::IsHelperEnding() ? 1 : 0) | (System::UpscalerProcess::IsEnding("SR bridge") ? 2 : 0);
}

BOOL WINAPI DllMain(HMODULE module, DWORD, void*)
{
   self = module;
   return TRUE;
}

#else
namespace {
using StartAndEnd = DWORD (*)(HANDLE);
using GetEnding = DWORD (*)();
constexpr DWORD LONG_MS = 20'000; // For a slow PC. The helper itself goes on for longer.

int failures = 0;

void Check(bool passed, const char* what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what);
   failures += passed ? 0 : 1;
}

// Null once it's gone
HANDLE Open(DWORD process)
{
   return process ? OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process) : nullptr;
}

// Before `released` is set, so that both are seen while the helper lives
struct Helper
{
   HMODULE luma = LoadLibraryW(L"HelperEndLuma.dll");
   HANDLE released = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   HANDLE process = nullptr;

   Helper()
   {
      const auto start = reinterpret_cast<StartAndEnd>(GetProcAddress(luma, "TestStartAndEnd"));
      process = start ? Open(start(released)) : nullptr;
   }

   bool IsRunning() const { return process && WaitForSingleObject(process, 0) == WAIT_TIMEOUT; }

   bool Ends() const
   {
      DWORD code = 0;
      return process && WaitForSingleObject(process, LONG_MS) == WAIT_OBJECT_0 && GetExitCodeProcess(process, &code) && code == ERROR_TIMEOUT;
   }
};

int RunGameThatExits()
{
   const HMODULE luma = LoadLibraryW(L"HelperEndLuma.dll");
   ExitProcess(reinterpret_cast<StartAndEnd>(GetProcAddress(luma, "TestStartAndEnd"))(nullptr));
}
} // namespace

int main(int argc, char**)
{
   setvbuf(stdout, nullptr, _IONBF, 0);
   if (argc > 1)
      return RunGameThatExits();
   {
      const Helper helper;
      Check(helper.IsRunning() && WaitForSingleObject(helper.released, 0) == WAIT_TIMEOUT, "end: the game's thread goes on while the helper still runs, with what it uses");
      const auto get_ending = reinterpret_cast<GetEnding>(GetProcAddress(helper.luma, "TestGetEnding"));
      Check(get_ending() == 1, "end: until then no other of its kind starts, and an upscaler's can");
      Check(helper.Ends(), "end: it's terminated once it took too long");
      Check(WaitForSingleObject(helper.released, LONG_MS) == WAIT_OBJECT_0, "end: and what it used goes after it");
      const ULONGLONG start = GetTickCount64();
      while (get_ending() != 0 && GetTickCount64() - start < LONG_MS)
         Sleep(1);
      Check(get_ending() == 0, "end: then the next can start");
      FreeLibrary(helper.luma);
   }
   {
      const Helper helper;
      FreeLibrary(helper.luma);
      Check(helper.IsRunning() && GetModuleHandleW(L"HelperEndLuma.dll"), "unload: Luma's dll stays while the helper ends");
      Check(helper.Ends() && WaitForSingleObject(helper.released, LONG_MS) == WAIT_OBJECT_0, "unload: which it does");
      const ULONGLONG start = GetTickCount64();
      while (GetModuleHandleW(L"HelperEndLuma.dll") && GetTickCount64() - start < LONG_MS)
         Sleep(1);
      Check(!GetModuleHandleW(L"HelperEndLuma.dll"), "unload: then the dll goes");
   }
   {
      wchar_t path[MAX_PATH] = {};
      GetModuleFileNameW(nullptr, path, MAX_PATH);
      std::wstring command = L"\"" + std::wstring(path) + L"\" exits";
      STARTUPINFOW startup = {.cb = sizeof(startup)};
      PROCESS_INFORMATION game = {};
      DWORD id = 0;
      if (CreateProcessW(path, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &game))
      {
         WaitForSingleObject(game.hProcess, LONG_MS);
         GetExitCodeProcess(game.hProcess, &id);
      }
      const HANDLE helper = Open(id);
      Check(id != 0 && id != STILL_ACTIVE && (!helper || WaitForSingleObject(helper, LONG_MS) == WAIT_OBJECT_0), "exit: the helper ends with a game that exits meanwhile");
   }
   std::printf("%d failed\n", failures);
   return failures;
}
#endif
