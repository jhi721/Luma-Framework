// The shaders' code is kept once, can be read back, and is outside of a 32-bit process's address space. Run.cmd builds it. Exit code: the failures.

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <Windows.h>

#include "Shaders/ShaderCode.hpp"

using namespace Luma::Shaders;

namespace {
int failures = 0;

void Check(bool passed, const char* name)
{
   std::printf("  %s %s\n", passed ? "ok  " : "FAIL", name);
   failures += passed ? 0 : 1;
}

// Other code for each index, of about the size of DXVK's shaders and never the same alignment
std::vector<uint8_t> MakeCode(uint32_t index)
{
   std::vector<uint32_t> words(3000 + index % 2001);
   for (size_t i = 0; i < words.size(); i++)
      words[i] = index * 2654435761u + uint32_t(i);
   std::vector<uint8_t> bytes(words.size() * sizeof(uint32_t));
   std::memcpy(bytes.data(), words.data(), bytes.size());
   return bytes;
}

bool Same(const StoredCode& code, const std::vector<uint8_t>& expected)
{
   const StoredCode::View view = code.Read();
   return std::ranges::equal(view.Get(), expected);
}

size_t GetUsedAddresses()
{
   MEMORYSTATUSEX status = {.dwLength = sizeof(status)};
   GlobalMemoryStatusEx(&status);
   return size_t(status.ullTotalVirtual - status.ullAvailVirtual);
}
} // namespace

int main()
{
   constexpr uint32_t COUNT = 12000, THREADS = 4;
   Check(StoredCode().IsEmpty() && StoredCode().Read().Get().empty(), "no code reads as empty");
   Check(KeepCode(1, {}).IsEmpty(), "empty code isn't kept");

   std::vector<StoredCode> kept(COUNT);
   const size_t before = GetUsedAddresses();
   size_t total = 0;
   for (uint32_t i = 0; i < COUNT; i++)
      total += MakeCode(i).size();
   std::vector<std::thread> threads;
   for (uint32_t t = 0; t < THREADS; t++)
   {
      threads.emplace_back([&, t] {
         for (uint32_t i = t; i < COUNT; i += THREADS)
            kept[i] = KeepCode(i, MakeCode(i));
      });
   }
   for (std::thread& thread : threads)
      thread.join();
   threads.clear();
   const size_t used = GetUsedAddresses() - before;
   std::printf("  %zu MB of code take %zu MB of the address space\n", total >> 20, used >> 20);
#ifndef _WIN64
   Check(used < total / 8, "the code is outside of the address space");
#endif

   std::atomic<uint32_t> wrong = 0;
   for (uint32_t t = 0; t < THREADS; t++)
   {
      threads.emplace_back([&, t] {
         for (uint32_t i = t; i < COUNT; i += THREADS)
            wrong += !Same(kept[i], MakeCode(i));
      });
   }
   for (std::thread& thread : threads)
      thread.join();
   Check(wrong == 0, "all of it reads back");
   Check(GetUsedAddresses() - before < used + (32u << 20), "reading leaves nothing mapped");

   Check(KeepCode(5, MakeCode(5)).Read().Get().size() == MakeCode(5).size() && Same(KeepCode(5, MakeCode(5)), MakeCode(5)), "the same code again is found");
   std::vector<uint8_t> longer = MakeCode(5);
   longer.resize(longer.size() + 4, 7);
   Check(Same(KeepCode(5, longer), longer) && Same(kept[5], MakeCode(5)), "another code with the same hash is told apart by its size");
   const std::vector<uint8_t> large(20 << 20, 42);
   Check(Same(KeepCode(COUNT, large), large), "one larger than a section");

   StoredCode::View view = kept[1].Read();
   const StoredCode::View moved = std::move(view);
   Check(view.Get().empty() && std::ranges::equal(moved.Get(), MakeCode(1)), "a view can be moved");
   std::printf("%d failures\n", failures);
   return failures;
}
