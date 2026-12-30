#pragma once

// The measurement, the same for any API: phases of many calls, on several threads at once, and what Luma allocates and locks in them

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include <Windows.h>

constexpr uint32_t MAX_THREADS = 8;

[[noreturn]] void Fail(const char* what, long result);
// Prints it, and counts a failure
void Report(bool passed, const std::string& what);
int GetFailures();

inline void Check(HRESULT result, const char* what)
{
   if (FAILED(result))
      Fail(what, result);
}

// Of this thread
struct Counts
{
   uint64_t allocations = 0, allocated = 0; // The last one in bytes
   uint64_t locks = 0, waits = 0, waited = 0; // The last one in ticks
};

int64_t GetTicks();
const Counts& GetCounts();
// The allocations and locks of `module` go through the counting functions while it's on
void FindImports(HMODULE module);

// Starts each phase on all the threads at once. It spins, as waking a thread takes as long as some phases.
class Barrier
{
public:
   explicit Barrier(uint32_t count) : count(count) {}

   void Wait()
   {
      const uint32_t current = generation;
      if (++arrived == count)
      {
         arrived = 0;
         ++generation;
         return;
      }
      while (generation == current)
         YieldProcessor();
   }

private:
   const uint32_t count;
   std::atomic<uint32_t> arrived = 0, generation = 0;
};

enum class Kind
{
   Warm, // Nothing of it is kept
   Timed,
   Counted, // The counting itself takes time
};

struct PhaseResult
{
   std::vector<double> ticks; // Of each frame
   Counts counted;
};

// Runs a thread's phases of a frame. The threads must run the same ones in the same order.
struct Recorder
{
   std::vector<PhaseResult>& phases;
   Kind kind;
   Barrier& barrier;
   uint32_t operations;

   // `work` for each operation
   template <typename Work>
   void Run(uint32_t phase, Work&& work)
   {
      barrier.Wait();
      const Counts before = GetCounts();
      const int64_t start = GetTicks();
      for (uint32_t i = 0; i < operations; i++)
         work(i);
      Keep(phase, start, GetTicks(), before);
   }

private:
   void Keep(uint32_t phase, int64_t start, int64_t end, const Counts& before);
};

struct Scene
{
   std::span<const char* const> phases; // Their names
   uint32_t operations = 0; // Of each phase, on each thread
   std::function<void()> begin_frame;
   std::function<void(uint32_t thread, Recorder& recorder)> record;
   std::function<void(uint32_t threads)> end_frame; // Until the GPU is done with it
};

struct Mode
{
   bool has_luma = false;
   bool validates = false; // Few operations, with the debug layer
};

// Prints a result line for each phase that `scene` recorded
void Measure(const Scene& scene, const Mode& mode, uint32_t threads, bool motion);
// Without a measurement, for what must be ready first
void RunWarmFrames(const Scene& scene, uint32_t threads, uint32_t frames);
// Until Luma's threads have compiled its shaders
void WaitUntilIdle();

struct IDXGIAdapter1;
void RunD3D11(IDXGIAdapter1* adapter, HMODULE luma, const Mode& mode);
void RunD3D12(IDXGIAdapter1* adapter, const Mode& mode);

// The bytecode of an entry point of Scene.hlsl
std::vector<std::byte> CompileScene(const char* entry, const char* target, int variant);

// Scene.hlsl's constants
struct Object
{
   float color[4] = {};
   float world[12] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
   float view_projection[16] = {1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f};
};

// Each at its own place, by which the motion vectors find it in the last frame
Object MakeObject(uint32_t index);

constexpr float TRIANGLE[3][3] = {{-0.05f, -0.05f, 0.5f}, {0.f, 0.05f, 0.5f}, {0.05f, -0.05f, 0.5f}};
constexpr uint32_t TEXTURES = 4; // Of a draw
constexpr uint32_t KEPT_TEXTURES = 1024; // The draws use them in turns. They make Luma's tables as large as in a game.
