#pragma once

#include <cstdint>
#include <cstdio>
#include <string_view>

#include "Game/GameRegistry.hpp"
#include "Hooks/HookScope.hpp"
#include "Hooks/Vulkan/VulkanDispatch.hpp"

// What the tests of the detours, the handlers and the events have in common. It has the definitions: for the one .cpp of a test.

namespace {
Luma::Game::Vulkan::Events events;
Luma::Hooks::Vulkan::DeviceDispatch device; // Its functions are the test's driver
const Luma::Hooks::Vulkan::DeviceDispatch* found_device = &device; // Null for one Luma didn't see
int failures = 0;

template <typename Handle>
Handle Make(uintptr_t value)
{
   return Handle(value);
}

template <typename Handle>
uint64_t Id(Handle handle)
{
   return uint64_t(handle);
}

void Expect(std::string_view what, bool right)
{
   if (right)
      return;
   failures++;
   printf("  FAIL %.*s\n", int(what.size()), what.data());
}

// How many of Luma's scopes this thread is in. Inline: only for a test that links HookScope.cpp.
inline uint32_t GetScopeDepth()
{
   return Luma::Hooks::Scope::Suspension().depth;
}
} // namespace

const Luma::Game::Vulkan::Events& Luma::Game::Registry::GetVulkanEvents()
{
   return events;
}

const Luma::Hooks::Vulkan::DeviceDispatch* Luma::Hooks::Vulkan::FindDeviceCached(const void*)
{
   return found_device;
}
