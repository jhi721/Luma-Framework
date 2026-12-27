// Writes the stacks of all threads of a test app that hangs (Harness.py): HangDump.exe <process id> <file>. Built for the app's platform: a 64 bit process
// writes a 32 bit one's dump without its 32 bit stacks. Exit code: 0, or the error.
#include <cstdlib>

#include <Windows.h>

#include <DbgHelp.h>

int wmain(int argc, wchar_t** argv)
{
   if (argc != 3)
      return ERROR_BAD_ARGUMENTS;
   const DWORD id = wcstoul(argv[1], nullptr, 10);
   const HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_DUP_HANDLE, FALSE, id);
   if (!process)
      return int(GetLastError());
   const HANDLE file = CreateFileW(argv[2], GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   if (file == INVALID_HANDLE_VALUE)
      return int(GetLastError());
   const BOOL written = MiniDumpWriteDump(process, id, file, MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules), nullptr, nullptr, nullptr);
   return written ? 0 : int(GetLastError());
}
