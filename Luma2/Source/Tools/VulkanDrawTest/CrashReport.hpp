#pragma once
// What a test app prints and writes when it ends by a crash or an abort, in a layer or a driver too: the thread's stack, and Crash.dmp next to the app.
// PDBs are found where the modules name them, in this folder and in the Vulkan SDK's. Needs /MD, whose abort() the validation layer shares, and dbghelp.lib.
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include <Windows.h>

#include <DbgHelp.h>

namespace CrashReport {
inline void Write(EXCEPTION_POINTERS* exception)
{
   static std::recursive_mutex mutex; // Kept: the process ends here
   static bool written = false;
   mutex.lock();
   if (written)
      return;
   written = true;
   const HANDLE process = GetCurrentProcess();
   CONTEXT context = *exception->ContextRecord;
   printf("CRASH 0x%08lX in thread %lu:\n", exception->ExceptionRecord->ExceptionCode, GetCurrentThreadId());
   const HANDLE file = CreateFileW(L"Crash.dmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
   MINIDUMP_EXCEPTION_INFORMATION information = {.ThreadId = GetCurrentThreadId(), .ExceptionPointers = exception, .ClientPointers = FALSE};
   const BOOL dumped = MiniDumpWriteDump(process, GetCurrentProcessId(), file, MINIDUMP_TYPE(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules), &information, nullptr, nullptr);
   printf("  Crash.dmp: %s\n", dumped ? "written" : "failed");
   fflush(stdout);
   CloseHandle(file);
   SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS);
   char sdk[MAX_PATH] = "";
   GetEnvironmentVariableA("VULKAN_SDK", sdk, MAX_PATH);
   SymInitialize(process, (std::string(".;") + sdk + "\\Bin").c_str(), TRUE);
#ifdef _M_X64
   constexpr DWORD MACHINE = IMAGE_FILE_MACHINE_AMD64;
   STACKFRAME64 frame = {.AddrPC = {context.Rip, 0, AddrModeFlat}, .AddrFrame = {context.Rbp, 0, AddrModeFlat}, .AddrStack = {context.Rsp, 0, AddrModeFlat}};
#else
   constexpr DWORD MACHINE = IMAGE_FILE_MACHINE_I386;
   STACKFRAME64 frame = {.AddrPC = {context.Eip, 0, AddrModeFlat}, .AddrFrame = {context.Ebp, 0, AddrModeFlat}, .AddrStack = {context.Esp, 0, AddrModeFlat}};
#endif
   for (int i = 0; i < 48 && StackWalk64(MACHINE, process, GetCurrentThread(), &frame, &context, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) && frame.AddrPC.Offset; i++)
   {
      const DWORD64 address = frame.AddrPC.Offset;
      char module[MAX_PATH] = "?";
      const DWORD64 base = SymGetModuleBase64(process, address);
      GetModuleFileNameA(reinterpret_cast<HMODULE>(uintptr_t(base)), module, MAX_PATH);
      const char* const name = strrchr(module, '\\') ? strrchr(module, '\\') + 1 : module;
      alignas(SYMBOL_INFO) char buffer[sizeof(SYMBOL_INFO) + 512] = {};
      auto& symbol = *reinterpret_cast<SYMBOL_INFO*>(buffer);
      symbol.SizeOfStruct = sizeof(SYMBOL_INFO);
      symbol.MaxNameLen = 512;
      DWORD64 offset = 0;
      if (SymFromAddr(process, address, &offset, &symbol))
         printf("  %s!%s+0x%llX\n", name, symbol.Name, offset);
      else
         printf("  %s+0x%llX\n", name, address - base);
   }
   fflush(stdout);
}

inline LONG WINAPI OnException(EXCEPTION_POINTERS* exception)
{
   Write(exception);
   TerminateProcess(GetCurrentProcess(), exception->ExceptionRecord->ExceptionCode);
   return EXCEPTION_EXECUTE_HANDLER;
}

// An abort() and a bad argument of the C runtime end the process past every exception filter
inline void WriteHere(DWORD code)
{
   CONTEXT context = {};
   RtlCaptureContext(&context);
   EXCEPTION_RECORD record = {.ExceptionCode = code};
   EXCEPTION_POINTERS pointers = {&record, &context};
   OnException(&pointers);
}

inline void Install()
{
   SetUnhandledExceptionFilter(&OnException);
   signal(SIGABRT, [](int) { WriteHere(STATUS_FATAL_APP_EXIT); });
   _set_invalid_parameter_handler([](const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) { WriteHere(STATUS_INVALID_PARAMETER); });
}
} // namespace CrashReport
