#pragma once

#include <cstdio>
#include <cstring>

#include <Windows.h>
#include <vulkan/vulkan.h>

// For a test app's validation callback, after it printed the error. The layer tells it before it passes the call on, whether the app or Luma made
// it: the app ends there, so nothing that is known to be wrong is submitted. A driver error can take the whole PC down.
inline void EndAtValidationError(const VkDebugUtilsMessengerCallbackDataEXT& data)
{
   // What is left when the device goes: each object has a message of its own, and nothing is submitted any more
   if (data.pMessageIdName && strncmp(data.pMessageIdName, "VUID-vkDestroyDevice-", 21) == 0)
      return;
   printf("FAILED: ended at a validation error, before anything of it was submitted\n");
   fflush(stdout);
   TerminateProcess(GetCurrentProcess(), 1);
}
