// A game that calls the exports of Luma's vulkan-1.dll, with a fake of the system's one behind it (Run.py)

#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <Windows.h>

#include <process.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan_core.h>

#include "Checks.hpp"
#include "FakeVulkan.hpp"

namespace {
using NamedFunction = const char*(__cdecl*)(const void** caller);

constexpr const char* NAMES[] = {
#define X(name) #name,
#include "Names.hpp"
#undef X
};

HMODULE luma = nullptr;

template <typename Function>
Function Get(const char* name)
{
   const auto function = reinterpret_cast<Function>(GetProcAddress(luma, name));
   if (!function)
   {
      std::printf("FAILED %s isn't exported\n", name);
      std::exit(1);
   }
   return function;
}

bool IsInTest(const void* address)
{
   HMODULE module = nullptr;
   GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(address), &module);
   return module == GetModuleHandleW(nullptr);
}

// One call of each function that tells its arguments
void CheckArguments(const std::string& when)
{
   Received received = {};
   const auto command_buffer = reinterpret_cast<VkCommandBuffer>(&received);
   const auto is_from = [&received](const char* name) { return received.name && std::strcmp(received.name, name) == 0 && IsInTest(received.caller); };

   Get<PFN_vkCmdSetDepthBias>("vkCmdSetDepthBias")(command_buffer, 1.5f, -2.25f, 1e-30f);
   Check(is_from("vkCmdSetDepthBias") && received.floats[0] == 1.5f && received.floats[1] == -2.25f && received.floats[2] == 1e-30f, when + ": vkCmdSetDepthBias, three floats");

   Get<PFN_vkCmdSetLineWidth>("vkCmdSetLineWidth")(command_buffer, 0.1f);
   Check(is_from("vkCmdSetLineWidth") && received.floats[0] == 0.1f, when + ": vkCmdSetLineWidth, a float");

   const VkMemoryBarrier memory = {};
   const VkBufferMemoryBarrier buffer = {};
   const VkImageMemoryBarrier image = {};
   Get<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(command_buffer, 0x80000001, 0x80000002, 0x80000003, 4, &memory, 5, &buffer, 6, &image);
   const uint64_t expected[] = {0x80000001, 0x80000002, 0x80000003, 4, uintptr_t(&memory), 5, uintptr_t(&buffer), 6, uintptr_t(&image)};
   Check(is_from("vkCmdPipelineBarrier") && std::memcmp(received.integers, expected, sizeof(expected)) == 0, when + ": vkCmdPipelineBarrier, ten arguments");

   const VkBufferDeviceAddressInfo info = {};
   const VkDeviceAddress address = Get<PFN_vkGetBufferDeviceAddress>("vkGetBufferDeviceAddress")(reinterpret_cast<VkDevice>(&received), &info);
   Check(is_from("vkGetBufferDeviceAddress") && received.integers[0] == uintptr_t(&info) && address == 0x123456789ABCDEF0, when + ": vkGetBufferDeviceAddress, a 64 bit result");
}

void CheckNames(const std::string& when)
{
   int wrong_names = 0;
   int wrong_callers = 0;
   for (const char* name : NAMES)
   {
      const void* caller = nullptr;
      const char* called = Get<NamedFunction>(name)(&caller);
      if (std::strcmp(called, name) != 0 && wrong_names++ == 0)
         std::printf("       %s calls %s\n", name, called);
      wrong_callers += IsInTest(caller) ? 0 : 1;
   }
   Check(wrong_names == 0, when + ": each of " + std::to_string(std::size(NAMES)) + " exports is the function of its name");
   Check(wrong_callers == 0, when + ": the caller they see is the game");
}

bool CheckOwnFunctions(VkResult result, bool has_functions)
{
   VkInstance instance = nullptr;
   VkDevice device = nullptr;
   return Get<PFN_vkCreateInstance>("vkCreateInstance")(nullptr, nullptr, &instance) == result && Get<PFN_vkCreateDevice>("vkCreateDevice")(nullptr, nullptr, nullptr, &device) == result &&
      (Get<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr")(nullptr, "") != nullptr) == has_functions &&
      (Get<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr")(nullptr, "") != nullptr) == has_functions;
}

// All of them at the first call of each function, the very first of which loads the system's dll
void CheckThreads()
{
   constexpr int THREADS = 16;
   std::barrier barrier(THREADS);
   std::atomic<int> wrong = 0;
   std::vector<std::thread> threads;
   for (int i = 0; i < THREADS; i++)
   {
      threads.emplace_back([&, i] {
         for (const char* name : NAMES)
         {
            const auto function = Get<NamedFunction>(name);
            const void* caller = nullptr;
            barrier.arrive_and_wait();
            if (name == NAMES[0])
               Sleep(i / 4 * 50); // Some while the dlls are still loading, each of which takes 200 ms
            if (std::strcmp(function(&caller), name) != 0 || !IsInTest(caller))
               wrong++;
         }
      });
   }
   for (std::thread& thread : threads)
      thread.join();
   Check(wrong == 0, std::to_string(THREADS) + " threads: each call reaches the function of its name");
}

// What a game finds that asks GetProcAddress. MISSING is Run.py's: the fakes don't have it.
void CheckFound(bool finds_stubs, bool finds_missing)
{
   constexpr const char* WITH_ARGUMENTS[] = {"vkCmdPipelineBarrier", "vkCmdSetDepthBias", "vkCmdSetLineWidth", "vkGetBufferDeviceAddress"};
   constexpr const char* MISSING = "vkUnmapMemory2";
   int wrong = 0;
   const auto check = [&wrong](const char* name, bool is_expected) {
      SetLastError(ERROR_SUCCESS);
      const bool is_found = GetProcAddress(luma, name) != nullptr;
      if ((is_found != is_expected || (!is_found && GetLastError() != ERROR_PROC_NOT_FOUND)) && wrong++ == 0)
         std::printf("       %s is %s, error %lu\n", name, is_found ? "found" : "not found", GetLastError());
   };
   for (const char* name : NAMES)
      check(name, finds_stubs);
   for (const char* name : WITH_ARGUMENTS)
      check(name, finds_stubs);
   Check(wrong == 0, finds_stubs ? "GetProcAddress finds each function that the system's dll has" : "GetProcAddress finds none of the functions that only call the system's dll");
   wrong = 0;
   check(MISSING, finds_missing);
   Check(wrong == 0, std::string("GetProcAddress ") + (finds_missing ? "finds " : "doesn't find ") + MISSING);
}

// ImportingGame.exe, which gets its imports before Luma's DllMain
void CheckImports(const std::wstring& mode, const std::filesystem::path& system)
{
   std::fflush(stdout);
   Check(_wspawnl(_P_WAIT, L"ImportingGame.exe", L"ImportingGame.exe", mode.c_str(), (L'"' + system.wstring() + L'"').c_str(), nullptr) == 0, "the game that imports them");
}
} // namespace

int main(int argc, char** argv)
{
   if (argc != 3)
      return 1;
   const std::filesystem::path folder = std::filesystem::current_path();
   const std::filesystem::path system = folder / argv[1];
   std::string_view mode = argv[2];
   if (mode == "hooked")
   {
      SetEnvironmentVariableW(L"LUMA_TEST_HOOK", L"1"); // ImportingGame.exe gets it too
      mode = "calls";
   }
   SetSystem(system);
   EndIfStuck();
   luma = LoadLibraryW((folder / "vulkan-1.dll").c_str());
   if (!luma)
   {
      std::printf("FAILED Luma's vulkan-1.dll, error %lu\n", GetLastError());
      return 1;
   }
   const auto is_loaded = [&system] { return GetModuleHandleW((system / "vulkan-1.dll").c_str()) != nullptr; };
   if (mode != "itself")
      Check(!is_loaded() && !GetModuleHandleW(L"FakeWineVulkan.dll"), "the system's vulkan-1.dll isn't loaded with Luma's");
   const bool is_unknown = mode == "itself" || mode == "damaged";
   if (is_unknown)
      Check(GetLog().contains(mode == "itself" ? "Luma itself" : "can't be read"), "the log tells that the exports stay: " + GetLog());
   CheckFound(mode != "nothing", is_unknown);

   if (mode == "calls")
   {
      CheckArguments("first calls");
      CheckNames("first calls");
      Check(is_loaded(), "the first call loads the system's vulkan-1.dll");
      Check(CheckOwnFunctions(VK_INCOMPLETE, true), "Luma's own functions call the system's");
      // Without a fake to find: nothing asks again
      SetSystem(folder / "Nowhere");
      CheckArguments("later calls");
      CheckNames("later calls");
      Check(CheckOwnFunctions(VK_INCOMPLETE, true), "later calls: Luma's own functions don't look the system's up again");
      Check(Get<DWORD (*)()>("LumaTestGetVersionSize")() != 0, "another delay-loaded dll is the linker's helper's");
   }
   else if (mode == "threads")
   {
      CheckThreads();
   }
   else
   {
      Check(CheckOwnFunctions(VK_ERROR_INITIALIZATION_FAILED, false), "Luma's own functions return an error");
      Check(GetLog().contains("error") != (mode == "itself"), "the log has the reason: " + GetLog());
      SetSystem(folder / "System");
      Check(CheckOwnFunctions(VK_INCOMPLETE, true), "once there is one: Luma's own functions find it");
   }
   if (mode == "calls" || mode == "nothing")
   {
      SetSystem(system);
      CheckImports(std::wstring(mode.begin(), mode.end()), folder / "System");
   }
   return failures;
}
