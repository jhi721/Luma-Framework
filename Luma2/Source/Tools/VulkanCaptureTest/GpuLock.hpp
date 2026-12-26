#pragma once

#include <cstdio>

#include <Windows.h>

// A test app only uses a gpu under GpuLock.py: a direct start could run beside another test, or while they're off
inline void RequireGpuLock()
{
   if (GetEnvironmentVariableW(L"LUMA_GPU_LOCK", nullptr, 0) != 0)
      return;
   printf("FAILED: not started through GpuLock.py\n");
   fflush(stdout);
   ExitProcess(99);
}
