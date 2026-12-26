// A Luma-Upscaler.exe whose frame generation doesn't start, for the runs about that: what it does is in LUMA_TEST_HELPER (see Check.py). All else is
// the real one's, which is next to it as Real-Upscaler.exe.

#include <cstdlib>
#include <string>
#include <string_view>

#include <Windows.h>

#include "Effects/FrameGeneration/FGBridgeProtocol.hpp"

using namespace Luma::Effects::FG;

namespace {
int RunReal(int argc, wchar_t** argv)
{
   std::wstring arguments = L"Real-Upscaler.exe";
   for (int i = 1; i < argc; i++)
      arguments += L" \"" + std::wstring(argv[i]) + L"\"";
   wchar_t path[MAX_PATH] = {};
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   const std::wstring_view own = path;
   const std::wstring real = std::wstring(own.substr(0, own.find_last_of(L'\\') + 1)) + L"Real-Upscaler.exe";
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION info = {};
   if (!CreateProcessW(real.c_str(), arguments.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info))
      return int(GetLastError());
   WaitForSingleObject(info.hProcess, INFINITE);
   DWORD code = 0;
   GetExitCodeProcess(info.hProcess, &code);
   return int(code);
}
} // namespace

int wmain(int argc, wchar_t** argv)
{
   if (argc != 4 || std::wstring_view(argv[1]) != Bridge::HELPER_ARGUMENT)
      return RunReal(argc, argv);
   char name[32] = {};
   GetEnvironmentVariableA("LUMA_TEST_HELPER", name, DWORD(std::size(name)));
   const std::string_view mode = name;
   if (mode == "old") // From before it generated frames: it doesn't know the argument
      return 1;
   const HANDLE parent = OpenProcess(PROCESS_DUP_HANDLE, FALSE, wcstoul(argv[2], nullptr, 10));
   HANDLE mapping = nullptr;
   DuplicateHandle(parent, reinterpret_cast<HANDLE>(uintptr_t(wcstoull(argv[3], nullptr, 10))), GetCurrentProcess(), &mapping, 0, FALSE, DUPLICATE_SAME_ACCESS);
   auto* const message = static_cast<Bridge::Message*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(Bridge::Message)));
   if (!message)
      return 2;
   if (mode == "refusedlss" && message->type != Type::DlssG)
      return RunReal(argc, argv);
   message->helper_version = mode == "version" ? Bridge::VERSION + 1 : Bridge::VERSION;
   message->state.store(mode == "version" ? Bridge::HelperState::WrongVersion : Bridge::HelperState::Failed, std::memory_order_release);
   return 1;
}
