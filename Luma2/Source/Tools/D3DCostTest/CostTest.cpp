// What Luma's hooks cost the CPU on D3D11 and D3D12: the time of each kind of call, on 1, 4 and 8 threads at once, and in frames of their own the allocations and
// locks of Luma's. Run.py starts it with several builds in turns, and without Luma for the driver's own time.
// Usage: CostTest.exe d3d11|d3d12 nvidia|amd <the module's dxgi.dll>|none [validate]. Exit code: the failures.
// It prints "result <motion vectors> <threads> <phase> <ns> <allocations> <bytes> <locks> <waits> <ns waited>", all per operation, and "value <name> <number>".

#include "Cost.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string_view>
#include <thread>
#include <utility>

#include <Psapi.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <malloc.h>
#include <wrl/client.h>

#include "../VulkanCaptureTest/GpuLock.hpp"
#include "Scene.hpp"

using Microsoft::WRL::ComPtr;

namespace {
int failures = 0;
thread_local constinit Counts counts;

// ---- What Luma allocates and locks, by its imports ----

void* Added(void* memory)
{
   if (memory)
   {
      counts.allocations++;
      counts.allocated += _msize(memory);
   }
   return memory;
}

void* __cdecl CountedMalloc(size_t size) { return Added(malloc(size)); }

void* __cdecl CountedCalloc(size_t count, size_t size) { return Added(calloc(count, size)); }

void* __cdecl CountedRealloc(void* memory, size_t size) { return Added(realloc(memory, size)); }

// Tries the lock first, to count and time only the waits for another thread
template <typename Try, typename Wait>
void CountLock(Try&& try_lock, Wait&& wait)
{
   counts.locks++;
   if (try_lock())
      return;
   counts.waits++;
   const int64_t start = GetTicks();
   wait();
   counts.waited += uint64_t(GetTicks() - start);
}

void WINAPI CountedExclusive(PSRWLOCK lock)
{
   CountLock([&] { return TryAcquireSRWLockExclusive(lock) != 0; }, [&] { AcquireSRWLockExclusive(lock); });
}

void WINAPI CountedShared(PSRWLOCK lock)
{
   CountLock([&] { return TryAcquireSRWLockShared(lock) != 0; }, [&] { AcquireSRWLockShared(lock); });
}

using MutexFunction = int(__cdecl*)(void*); // 0: it's locked
MutexFunction lock_mutex = nullptr, try_mutex = nullptr;

int __cdecl CountedMutex(void* mutex)
{
   int result = 0;
   CountLock([&] { return try_mutex(mutex) == 0; }, [&] { result = lock_mutex(mutex); });
   return result;
}

struct Import
{
   const char* name = nullptr;
   void* counted = nullptr;
   std::vector<std::pair<void**, void*>> entries = {}; // With what they had
};

Import imports[] = {{"malloc", reinterpret_cast<void*>(&CountedMalloc)}, {"calloc", reinterpret_cast<void*>(&CountedCalloc)}, {"realloc", reinterpret_cast<void*>(&CountedRealloc)},
   {"AcquireSRWLockExclusive", reinterpret_cast<void*>(&CountedExclusive)}, {"AcquireSRWLockShared", reinterpret_cast<void*>(&CountedShared)},
   {"_Mtx_lock", reinterpret_cast<void*>(&CountedMutex)}};

// Safe while Luma's threads run: the counted functions work on the same memory and locks as the original ones
void SetCounting(bool counting)
{
   for (const Import& import : imports)
   {
      for (const auto& [entry, original] : import.entries)
      {
         DWORD protection = 0;
         if (!VirtualProtect(entry, sizeof(*entry), PAGE_READWRITE, &protection))
            Fail("VirtualProtect", long(GetLastError()));
         InterlockedExchangePointer(entry, counting ? import.counted : original);
         VirtualProtect(entry, sizeof(*entry), protection, &protection);
      }
   }
}

// ---- The frames ----

using Results = std::array<std::vector<PhaseResult>, MAX_THREADS>;

// A core of its own for each, without its second thread where there are enough of them. The first one has most of Windows' interrupts: it's the last choice.
void Pin(uint32_t thread)
{
   const uint32_t processors = std::min(GetActiveProcessorCount(0), DWORD(64));
   const uint32_t processor = processors >= MAX_THREADS * 2 ? (thread + 1) * 2 % (MAX_THREADS * 2) : (thread + 1) % processors;
   if (SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << processor) == 0)
      Fail("SetThreadAffinityMask", long(GetLastError()));
}

void RunFrames(const Scene& scene, Results& results, uint32_t threads, Kind kind, uint32_t frames)
{
   Barrier barrier(threads);
   const auto work = [&](uint32_t thread) {
      Pin(thread);
      for (uint32_t frame = 0; frame < frames; frame++)
      {
         if (thread == 0)
            scene.begin_frame();
         Recorder recorder = {.phases = results[thread], .kind = kind, .barrier = barrier, .operations = scene.operations};
         barrier.Wait();
         scene.record(thread, recorder);
         barrier.Wait();
         if (thread == 0)
            scene.end_frame(threads);
         barrier.Wait(); // The next frame resets what this one used
      }
   };
   std::vector<std::jthread> others;
   for (uint32_t i = 1; i < threads; i++)
      others.emplace_back(work, i);
   work(0);
}

Results MakeResults(const Scene& scene)
{
   Results results;
   results.fill(std::vector<PhaseResult>(scene.phases.size()));
   return results;
}

double GetMedian(std::vector<double> values)
{
   std::ranges::nth_element(values, values.begin() + values.size() / 2);
   return values[values.size() / 2];
}

ComPtr<IDXGIAdapter1> FindAdapter(HMODULE dxgi, UINT vendor)
{
   const auto create = reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(dxgi, "CreateDXGIFactory1"));
   if (!create)
      Fail("CreateDXGIFactory1's export", long(GetLastError()));
   ComPtr<IDXGIFactory1> factory;
   Check(create(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
   ComPtr<IDXGIAdapter1> adapter;
   for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); i++)
   {
      DXGI_ADAPTER_DESC1 desc = {};
      if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == vendor)
         return adapter;
   }
   Fail("a GPU of the vendor", long(vendor));
}
} // namespace

void Fail(const char* what, long result)
{
   printf("FAILED: %s (0x%08lX)\n", what, result);
   fflush(stdout);
   // Without the drivers' and Luma's own ends, which other threads of a failed run can hang
   TerminateProcess(GetCurrentProcess(), 100);
   abort();
}

void Report(bool passed, const std::string& what)
{
   printf("%s: %s\n", passed ? "passed" : "FAILED", what.c_str());
   failures += !passed;
}

int GetFailures()
{
   return failures;
}

int64_t GetTicks()
{
   LARGE_INTEGER ticks;
   QueryPerformanceCounter(&ticks);
   return ticks.QuadPart;
}

const Counts& GetCounts()
{
   return counts;
}

void FindImports(HMODULE module)
{
   const HMODULE library = GetModuleHandleW(L"msvcp140.dll");
   lock_mutex = library ? reinterpret_cast<MutexFunction>(GetProcAddress(library, "_Mtx_lock")) : nullptr;
   try_mutex = library ? reinterpret_cast<MutexFunction>(GetProcAddress(library, "_Mtx_trylock")) : nullptr;
   if (!lock_mutex || !try_mutex)
      Fail("msvcp140.dll's mutexes", long(GetLastError()));
   auto* const base = reinterpret_cast<std::byte*>(module);
   const auto* const headers = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
   const auto* library_entry = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress);
   for (; library_entry->Name != 0; library_entry++)
   {
      const auto* name = reinterpret_cast<const IMAGE_THUNK_DATA*>(base + library_entry->OriginalFirstThunk);
      auto* function = reinterpret_cast<void**>(base + library_entry->FirstThunk);
      for (; name->u1.AddressOfData != 0; name++, function++)
      {
         if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal))
            continue;
         const std::string_view found = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData)->Name;
         for (Import& import : imports)
         {
            if (found == import.name)
               import.entries.emplace_back(function, *function);
         }
      }
   }
   for (const Import& import : imports)
      Report(!import.entries.empty(), std::string("Luma imports ") + import.name);
}

void Recorder::Keep(uint32_t phase, int64_t start, int64_t end, const Counts& before)
{
   if (kind == Kind::Timed)
      phases[phase].ticks.push_back(double(end - start));
   if (kind != Kind::Counted)
      return;
   Counts& counted = phases[phase].counted;
   counted.allocations += counts.allocations - before.allocations;
   counted.allocated += counts.allocated - before.allocated;
   counted.locks += counts.locks - before.locks;
   counted.waits += counts.waits - before.waits;
   counted.waited += counts.waited - before.waited;
}

void RunWarmFrames(const Scene& scene, uint32_t threads, uint32_t frames)
{
   Results results = MakeResults(scene);
   RunFrames(scene, results, threads, Kind::Warm, frames);
}

void Measure(const Scene& scene, const Mode& mode, uint32_t threads, bool motion)
{
   constexpr uint32_t WARM_FRAMES = 5, COUNTED_FRAMES = 5;
   constexpr uint64_t WARM_TIME = 150; // In ms: a core takes a while to reach its clock
   const uint32_t frames = mode.validates ? 2 : 25;
   Results results = MakeResults(scene);
   const uint64_t warm_start = GetTickCount64();
   do
      RunFrames(scene, results, threads, Kind::Warm, WARM_FRAMES);
   while (!mode.validates && GetTickCount64() - warm_start < WARM_TIME);
   RunFrames(scene, results, threads, Kind::Timed, frames);
   if (mode.has_luma)
   {
      SetCounting(true);
      RunFrames(scene, results, threads, Kind::Counted, COUNTED_FRAMES);
      SetCounting(false);
   }
   LARGE_INTEGER frequency;
   QueryPerformanceFrequency(&frequency);
   const double nanoseconds = 1e9 / double(frequency.QuadPart);
   for (size_t phase = 0; phase < scene.phases.size(); phase++)
   {
      if (results[0][phase].ticks.empty())
         continue;
      std::vector<double> means(frames);
      Counts total;
      for (const std::vector<PhaseResult>& result : std::span(results).first(threads))
      {
         for (uint32_t frame = 0; frame < frames; frame++)
            means[frame] += result[phase].ticks[frame] / threads;
         const Counts& counted = result[phase].counted;
         total.allocations += counted.allocations;
         total.allocated += counted.allocated;
         total.locks += counted.locks;
         total.waits += counted.waits;
         total.waited += counted.waited;
      }
      const double counted = double(scene.operations) * threads * COUNTED_FRAMES;
      printf("result %d %u %s %.2f %.3f %.1f %.3f %.4f %.2f\n", motion, threads, scene.phases[phase], GetMedian(means) * nanoseconds / scene.operations, double(total.allocations) / counted,
         double(total.allocated) / counted, double(total.locks) / counted, double(total.waits) / counted, double(total.waited) * nanoseconds / counted);
   }
   fflush(stdout);
}

void WaitUntilIdle()
{
   const auto get_time = [] {
      FILETIME created, exited, kernel, user;
      GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
      return (uint64_t(kernel.dwHighDateTime) << 32 | kernel.dwLowDateTime) + (uint64_t(user.dwHighDateTime) << 32 | user.dwLowDateTime);
   };
   constexpr uint64_t BUSY = 100'000; // 10 ms, in FILETIME's unit
   const uint64_t start = GetTickCount64();
   for (int idle = 0; idle < 3;)
   {
      if (GetTickCount64() - start > 120'000)
         Fail("Luma's threads don't come to rest", 0);
      const uint64_t before = get_time();
      Sleep(100);
      idle = get_time() - before < BUSY ? idle + 1 : 0;
   }
}

std::vector<std::byte> CompileScene(const char* entry, const char* target, int variant)
{
   const std::string value = std::to_string(variant);
   const D3D_SHADER_MACRO defines[] = {{"VARIANT", value.c_str()}, {}};
   ComPtr<ID3DBlob> code, errors;
   if (FAILED(D3DCompileFromFile(SOURCE_DIR L"Scene.hlsl", defines, nullptr, entry, target, 0, 0, &code, &errors)))
      Fail(errors ? static_cast<const char*>(errors->GetBufferPointer()) : "Scene.hlsl", 0);
   const auto* const data = static_cast<const std::byte*>(code->GetBufferPointer());
   return {data, data + code->GetBufferSize()};
}

Object MakeObject(uint32_t index)
{
   Object object;
   object.world[3] = float(index % 211) / 211.f * 1.8f - 0.9f;
   object.world[7] = float(index / 211 % 211) / 211.f * 1.8f - 0.9f;
   return object;
}

int main(int argc, char** argv)
{
   RequireGpuLock();
   if (argc < 4)
      Fail("usage: d3d11|d3d12 nvidia|amd <the module's dxgi.dll>|none [validate]", argc);
   const bool is_d3d12 = strcmp(argv[1], "d3d12") == 0;
   const Mode mode = {.has_luma = strcmp(argv[3], "none") != 0, .validates = argc > 4 && strcmp(argv[4], "validate") == 0};
   SetEnvironmentVariableW(API_VARIABLE, is_d3d12 ? L"d3d12" : L"d3d11");
   // Before the API's dll, which then imports from it, as in a game
   const HMODULE dxgi = mode.has_luma ? LoadLibraryA(argv[3]) : LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
   if (!dxgi)
      Fail("dxgi.dll", long(GetLastError()));
   if (!LoadLibraryExW(is_d3d12 ? L"d3d12.dll" : L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
      Fail("the API's dll", long(GetLastError()));
   if (mode.has_luma)
      FindImports(dxgi);
   const ComPtr<IDXGIAdapter1> adapter = FindAdapter(dxgi, strcmp(argv[2], "amd") == 0 ? 0x1002 : 0x10DE);
   SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
   if (is_d3d12)
      RunD3D12(adapter.Get(), mode);
   else
      RunD3D11(adapter.Get(), mode.has_luma ? dxgi : nullptr, mode);
   PROCESS_MEMORY_COUNTERS_EX memory = {.cb = sizeof(memory)};
   K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory));
   printf("value private_mb %.1f\n", double(memory.PrivateUsage) / (1 << 20));
   fflush(stdout);
   return GetFailures();
}
