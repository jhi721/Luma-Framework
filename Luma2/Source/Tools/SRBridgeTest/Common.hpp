#pragma once

// Shared by the tests of the bridge's clients: the Core services that they link, and the helper's process

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <Windows.h>
#include <DirectXPackedVector.h>
#include <dxgi1_6.h>
#include <tlhelp32.h>
#include <wrl/client.h>

#include "Effects/SuperResolution/SuperResolutionModule.hpp"
#include "Log/Log.hpp"
#include "Notifications/Notifications.hpp"
#include "Resources/ResourceDatabase.hpp"
#include "System/Modules.hpp"

namespace {
int failures = 0;
bool is_wine = false;
std::mutex log_mutex; // A helper that ends is logged from a thread of its own
std::string game_log;

// Of CopyDepth_CS
inline constexpr char COPY_DEPTH[] = "Texture2D<float> s : register(t0); RWTexture2D<float> t : register(u0);"
                                     "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID) { t[id.xy] = s.Load(int3(id.xy, 0)); }";

#define CHECK(condition) Check(bool(condition), #condition, __LINE__)

void Check(bool condition, const char* text, int line)
{
   std::printf("%s %s (line %d)\n", condition ? "  ok  " : "FAILED", text, line);
   failures += condition ? 0 : 1;
}

void ClearLog()
{
   const std::scoped_lock lock(log_mutex);
   game_log.clear();
}

bool HasLogged(std::string_view text)
{
   const std::scoped_lock lock(log_mutex);
   return game_log.contains(text);
}
} // namespace

void Luma::Log::Write(Level level, std::string_view message)
{
   std::printf("log %d: %.*s\n", int(level), int(message.size()), message.data());
   const std::scoped_lock lock(log_mutex);
   game_log.append(message).append("\n");
}

std::filesystem::path Luma::System::Modules::GetSelfDirectory()
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   return std::filesystem::path(path).parent_path();
}

std::string ReadHelperLog()
{
   std::ifstream file(Luma::System::Modules::GetSelfDirectory() / L"Luma-Upscaler.log");
   return std::string(std::istreambuf_iterator<char>(file), {});
}

namespace Luma::Notifications {
void Assert(std::string_view expression, std::string_view, const char*, int)
{
   std::printf("assert: %.*s\n", int(expression.size()), expression.data());
}

void Post(Kind, std::string, Duration) {} // Of the jobs, which have no message here
} // namespace Luma::Notifications

bool Luma::System::Modules::IsWine() { return is_wine; }

std::string_view Luma::Resources::Database::GetName(uint64_t key) { return key == Sr::COLOR ? "Color" : "Input"; }

namespace {
DWORD FindHelperOf(DWORD parent)
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
   DWORD found = 0;
   for (BOOL more = Process32FirstW(snapshot, &entry); more && !found; more = Process32NextW(snapshot, &entry))
      if (entry.th32ParentProcessID == parent && _wcsicmp(entry.szExeFile, L"Luma-Upscaler.exe") == 0)
         found = entry.th32ProcessID;
   CloseHandle(snapshot);
   return found;
}

// One that didn't leave in time was terminated: Windows doesn't wait until it's gone, and the driver can take seconds to let one go
bool IsHelperGone()
{
   constexpr ULONGLONG LONGEST = 30000;
   const ULONGLONG start = GetTickCount64();
   while (FindHelperOf(GetCurrentProcessId()) && GetTickCount64() - start < LONGEST)
      Sleep(10);
   std::printf("       gone %llu ms later\n", GetTickCount64() - start);
   return GetTickCount64() - start < LONGEST;
}

// By the client's own calls
template <typename Session, typename Device>
bool WaitUntilReady(Session& session, Device* device)
{
   const ULONGLONG start = GetTickCount64();
   while (!Reconnect(session, device))
   {
      if (GetTickCount64() - start > 30000)
         return false;
      Sleep(16);
   }
   std::printf("       ready after %llu ms\n", GetTickCount64() - start);
   return true;
}

// The client and the helper give back what they have for the draws of `prepared`, once
template <typename Session>
void CheckRelease(Session& session, Luma::Effects::SR::Type prepared)
{
   CHECK(session.IsPrepared(prepared));
   ReleaseTextures(session);
   CHECK(!session.IsPrepared(prepared) && GetStatus(session).empty());
   CHECK(std::ranges::none_of(session.connection->surfaces, [](const auto& surface) { return surface.shared != nullptr; }));
   const ULONGLONG start = GetTickCount64();
   while (!session.IsIdle() && session.IsConnected() && GetTickCount64() - start < 10000)
      Sleep(1);
   std::printf("       released after %llu ms\n", GetTickCount64() - start);
   CHECK(session.IsConnected() && session.IsIdle() && session.connection->message->success);
   ReleaseTextures(session); // Nothing is left: it isn't asked again
   CHECK(!session.connection->releasing);
}

// A refused Prepare also leaves memory in the helper. `prepare` asks for an output below the render resolution, which DLSS refuses.
// Where the card lacks a provider, that one is asked for.
template <typename Session, typename Prepare>
void CheckReleaseAfterRefusal(Session& session, Prepare&& prepare)
{
   using namespace Luma::Effects::SR;
   Type refused = Type::Dlss;
   for (const Type type : {Type::Dlss, Type::Fsr4, Type::XeSS})
      if (!session.connection->message->providers[size_t(type)].supported)
         refused = type;
   CHECK(prepare(refused) == false);
   const ULONGLONG start = GetTickCount64();
   while (!session.IsIdle() && session.IsConnected() && GetTickCount64() - start < 10000)
      Sleep(1);
   CHECK(session.IsConnected() && !prepare(refused).has_value());
   ReleaseTextures(session);
   CHECK(session.connection->releasing);
   while (!session.IsIdle() && session.IsConnected() && GetTickCount64() - start < 10000)
      Sleep(1);
   CHECK(session.IsConnected() && session.connection->message->success);
   ReleaseTextures(session);
   CHECK(!session.connection->releasing);
}

// The scenes' color: a horizontal gray gradient with values above 1, green outside the area (what a dynamic resolution doesn't draw)
float GetGradient(float u) { return 0.1f + 2.f * u; }

std::vector<DirectX::PackedVector::XMHALF4> MakeGradient(UINT width, UINT height, UINT area_width, UINT area_height)
{
   using DirectX::PackedVector::XMHALF4;
   std::vector<XMHALF4> pixels(size_t(width) * height);
   for (UINT y = 0; y < height; ++y)
      for (UINT x = 0; x < width; ++x)
      {
         const float value = GetGradient((x + 0.5f) / area_width);
         pixels[size_t(y) * width + x] = x < area_width && y < area_height ? XMHALF4(value, value, value, 1.f) : XMHALF4(0.f, 50.f, 0.f, 1.f);
      }
   return pixels;
}

// Null for WARP
Microsoft::WRL::ComPtr<IDXGIAdapter1> FindCard()
{
   char name[16] = {};
   GetEnvironmentVariableA("LUMA_TEST_GPU", name, DWORD(std::size(name)));
   const UINT vendor = std::string_view(name) == "nvidia" ? 0x10DE : (std::string_view(name) == "amd" ? 0x1002 : 0);
   Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
   Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
   if (!vendor || FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
      return nullptr;
   for (UINT i = 0; SUCCEEDED(factory->EnumAdapters1(i, &adapter)); ++i)
   {
      DXGI_ADAPTER_DESC1 desc = {};
      if (SUCCEEDED(adapter->GetDesc1(&desc)) && desc.VendorId == vendor)
         return adapter;
   }
   CHECK(!"the card of LUMA_TEST_GPU");
   return nullptr;
}

// A game that dies while its helper is starting: the job takes the helper with it. Suspended, as one inside a driver's call: it can't see the end of its game.
void TestDeadGame()
{
   wchar_t path[MAX_PATH];
   GetModuleFileNameW(nullptr, path, MAX_PATH);
   std::wstring args = std::format(L"\"{}\" game", path);
   STARTUPINFOW startup = {.cb = sizeof(startup)};
   PROCESS_INFORMATION game = {};
   const bool started = CreateProcessW(path, args.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &game);
   CHECK(started);
   if (!started)
      return;
   DWORD helper = 0;
   for (int i = 0; i < 2000 && !helper; ++i, Sleep(5))
      helper = FindHelperOf(game.dwProcessId);
   CHECK(helper);
   const HANDLE process = helper ? OpenProcess(SYNCHRONIZE | PROCESS_SUSPEND_RESUME | PROCESS_TERMINATE, FALSE, helper) : nullptr;
   const auto suspend = reinterpret_cast<LONG(NTAPI*)(HANDLE)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSuspendProcess"));
   CHECK(process && suspend && suspend(process) >= 0);
   TerminateProcess(game.hProcess, 1);
   const ULONGLONG start = GetTickCount64();
   CHECK(process && WaitForSingleObject(process, 30000) == WAIT_OBJECT_0); // NVIDIA's driver took more than 10 seconds to let one go, on a busy PC
   std::printf("       gone after %llu ms\n", GetTickCount64() - start);
   if (process)
   {
      TerminateProcess(process, 1); // What the job left
      CloseHandle(process);
   }
   CloseHandle(game.hThread);
   CloseHandle(game.hProcess);
}
} // namespace
