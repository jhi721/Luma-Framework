#pragma once

#include <cstdio>
#include <string>
#include <thread>

#include <Windows.h>

inline int failures = 0;

inline void Check(bool passed, const std::string& what)
{
   std::printf("%s %s\n", passed ? "  ok  " : "FAILED", what.c_str());
   failures += passed ? 0 : 1;
}

inline void SetSystem(const std::wstring& folder)
{
   SetEnvironmentVariableW(L"LUMA_TEST_SYSTEM", folder.c_str());
}

// Luma's last message
inline std::string GetLog()
{
   char log[256] = {};
   GetEnvironmentVariableA("LUMA_TEST_LOG", log, sizeof(log));
   return log;
}

inline void EndIfStuck()
{
   std::thread([] {
      Sleep(20'000);
      std::printf("FAILED it doesn't end: a stub that found itself jumps there forever\n");
      std::fflush(stdout);
      TerminateProcess(GetCurrentProcess(), 1);
   }).detach();
}
