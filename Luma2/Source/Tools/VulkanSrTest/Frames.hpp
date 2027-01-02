#pragma once

// What the test's apps do with the frames they read back, and with a helper that fails

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>

#include <vector>

#include <Windows.h>
#include <TlHelp32.h>
#include <dxgi1_4.h>
#include <winternl.h>

#include <DirectXPackedVector.h>

#include "../VulkanCaptureTest/VulkanApp.hpp"
#include "Steps.hpp"

using DirectX::PackedVector::XMConvertFloatToHalf;
using DirectX::PackedVector::XMConvertHalfToFloat;

inline constexpr uint32_t MARKER_SIZE = 16;
inline constexpr double MAX_OWN_ERROR = 0.085; // Of any frame: up to 7.8%, by its jitter
inline constexpr double REPLY_LIMIT = 4000.; // Of the bridge, in milliseconds, for a helper that never replies
inline constexpr double MAX_FRAME = 300.; // While the helper prepares a provider, however long that takes: nothing waits for it
inline constexpr std::array<float, 4> MARKER = {0.25f, 0.5f, 0.75f, 1.f};

struct Size
{
   uint32_t width = 0, height = 0;
   bool operator==(const Size&) const = default;
};

inline float Halton(int index, int base)
{
   float result = 0.f, fraction = 1.f;
   for (; index > 0; index /= base)
   {
      fraction /= float(base);
      result += fraction * float(index % base);
   }
   return result;
}

// Of Luma TAA
inline bool IsLowQuality()
{
   char quality[4] = {};
   GetEnvironmentVariableA("LUMA_TEST_QUALITY", quality, DWORD(std::size(quality)));
   return quality[0] == '0';
}

// The largest error of the right image: between those measured (RTX 4080 SUPER) with the right inputs and without the jitter, the smallest mistake.
// A motion vector or a jitter with the wrong sign has 1.5 to 4 times the right one's.
inline double GetMaxError(std::string_view provider, Step step)
{
   if (provider == "DLSS")
   {
      // 1.8% and 2.5%. Its other presets and ratios have up to 2.9%.
      const bool is_best = step == Step::Upscale || step == Step::Storage || step == Step::Shared || step == Step::Again;
      return is_best ? 0.022 : 0.03;
   }
   if (provider == "XeSS")
      return 0.04; // 3.5% and 4.6%
   if (provider == "FSR 4")
   {
      // Up to 2.7% before the step with a dropped command buffer, and in those with another size. The others: 2.9%.
      const bool is_best = step < Step::Dropped || step == Step::Dynamic || step == Step::Region;
      return is_best ? 0.0275 : 0.0305;
   }
   if (provider != "Luma TAA")
      return 0.041; // FSR 3: 3.6% and 4.6%
   return IsLowQuality() ? 0.047 : 0.0365; // Low: 4.2% and 5.2%, the others: 3.3% and 4.0%
}

struct Comparison
{
   double error = 0.; // Mean difference of x / (1 + x), of the reference's mean
   double highlights = 0.; // The mean of the brightest places, of the reference's
   float marker = 0.f; // The largest difference where the marker is
   float min_alpha = FLT_MAX, max_alpha = -FLT_MAX; // FSR 4 itself writes none
   size_t invalid = 0;
   std::string first_invalid;
};

inline Comparison Compare(const Buffer& output, const Buffer& reference, Size size, uint32_t output_width, float brightness, float min_value, bool is_unorm)
{
   const auto* found = reinterpret_cast<const uint16_t*>(output.data);
   const auto* wanted = reinterpret_cast<const uint16_t*>(reference.data);
   Comparison result;
   double wanted_sum = 0., bright_found = 0., bright_wanted = 0.;
   for (uint32_t y = 0; y < size.height; y++, found += size_t(output_width - size.width) * 4)
   {
      for (uint32_t x = 0; x < size.width; x++, found += 4, wanted += 4)
      {
         if (x >= MARKER_SIZE || y >= MARKER_SIZE)
         {
            const float value = XMConvertHalfToFloat(found[3]), alpha = std::isfinite(value) ? value : FLT_MAX;
            result.min_alpha = std::min(result.min_alpha, alpha);
            result.max_alpha = std::max(result.max_alpha, alpha);
         }
         for (size_t channel = 0; channel < 3; channel++)
         {
            const bool in_marker = x < MARKER_SIZE && y < MARKER_SIZE;
            const float value = XMConvertHalfToFloat(found[channel]) / (in_marker ? 1.f : brightness), truth = XMConvertHalfToFloat(wanted[channel]);
            if (!std::isfinite(value) || value < min_value)
            {
               if (result.invalid++ == 0)
                  result.first_invalid = std::format(", the first is {} at {},{}, channel {}, where the reference has {}", value, x, y, channel, truth);
               continue;
            }
            if (in_marker)
            {
               result.marker = std::max(result.marker, std::abs(value - (is_unorm ? 1.f : MARKER[channel] + 1.f)));
               continue;
            }
            result.error += std::abs(value / (1.f + value) - truth / (1.f + truth));
            wanted_sum += truth / (1.f + truth);
            if (truth > 5.9f)
            {
               bright_found += value;
               bright_wanted += truth;
            }
         }
      }
   }
   result.error /= wanted_sum;
   result.highlights = bright_wanted > 0. ? bright_found / bright_wanted : 0.;
   return result;
}

// This process's, in MB
inline double GetVideoMemory()
{
   static IDXGIAdapter3* const adapter = [] {
      VkPhysicalDeviceProperties properties = {};
      vkGetPhysicalDeviceProperties(physical_device, &properties);
      const auto create = reinterpret_cast<decltype(&CreateDXGIFactory1)>(GetProcAddress(LoadLibraryW(L"dxgi.dll"), "CreateDXGIFactory1"));
      IDXGIFactory1* factory = nullptr;
      IDXGIAdapter3* found = nullptr;
      IDXGIAdapter* candidate = nullptr;
      if (FAILED(create(IID_PPV_ARGS(&factory))))
         Fail("CreateDXGIFactory1", 0);
      for (UINT i = 0; !found && SUCCEEDED(factory->EnumAdapters(i, &candidate)); i++)
      {
         DXGI_ADAPTER_DESC desc = {};
         candidate->GetDesc(&desc);
         if (desc.VendorId == properties.vendorID && desc.DeviceId == properties.deviceID)
            candidate->QueryInterface(IID_PPV_ARGS(&found));
         candidate->Release();
      }
      factory->Release();
      return found;
   }();
   DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
   if (adapter)
      adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
   return double(info.CurrentUsage) / 1048576.;
}

// The GPU time, the video memory and the image of each upscaler with the same frames, a line each. Every frame is a submit of its own, and the
// upscalers take turns, so that what else the PC does is spread over them. The images of the first round go to files, as their halves.
template <typename DrawFrame>
void MeasureUpscalers(Size render, Size output, void (*choose)(const char*, int), void (*set_step)(int, int), const char* (*get_provider)(), const Buffer& image, const Buffer& reference, int& frame_index,
   DrawFrame&& draw_frame)
{
   struct Upscaler
   {
      const char* provider;
      int model;
      const char* name;
      std::vector<double> times = {}; // Of each round, the median in ms
      double error = 0., highlights = 0., memory = 0.;
   };

   constexpr int ROUNDS = 5, WARM = 32, FRAMES = 64;
   std::array upscalers = {Upscaler{"None", 0, "none"}, Upscaler{"FSR 3", 0, "FSR 3"}, Upscaler{"FSR 4", 2, "FSR 4 INT8"}, Upscaler{"FSR 4", 3, "FSR 4 INT8 RDNA 2"}, Upscaler{"FSR 4", 4, "FSR 4 INT8 Lite"}, Upscaler{"DLSS", 0, "DLSS"}};
   VkPhysicalDeviceProperties properties = {};
   vkGetPhysicalDeviceProperties(physical_device, &properties);
   for (int round = 0; round < ROUNDS; round++)
   {
      for (Upscaler& upscaler : upscalers)
      {
         double without = 0.;
         if (round == 0)
         {
            choose("None", 0);
            set_step(int(Step::Upscale), 0);
            for (int i = 0; i < 3 * RELEASE_FRAMES; i++) // What the one before had is released
               draw_frame(true, false);
            Sleep(500); // The system counts what the driver frees later
            draw_frame(true, false);
            without = GetVideoMemory();
         }
         choose(upscaler.provider, upscaler.model);
         set_step(int(Step::Upscale), 0);
         for (int i = 0; i < WARM; i++)
            draw_frame(true, false);
         if (round == 0)
         {
            Sleep(500);
            const double with = GetVideoMemory();
            upscaler.memory = with - without;
            printf("       %s: %.0f MB without it, %.0f MB with it\n", upscaler.name, without, with);
         }
         frame_index = 0; // The scene starts again, with a reset
         std::vector<double> times;
         int compared = 0;
         for (int i = 0; i < FRAMES; i++)
         {
            const bool reads = round == 0 && i >= FRAMES / 2 && i % 8 == 7;
            const double time = double(draw_frame(i % 8 == 0, reads)) * properties.limits.timestampPeriod / 1e6;
            if (!reads && i >= 8)
               times.push_back(time);
            if (!reads)
               continue;
            const Comparison result = Compare(image, reference, output, output.width, 1.f, 0.f, false);
            Report(result.invalid == 0, std::string(upscaler.name) + ", every value is a color", std::to_string(result.invalid) + result.first_invalid);
            upscaler.error += result.error;
            upscaler.highlights += result.highlights;
            compared++;
         }
         if (round == 0)
         {
            upscaler.error /= compared;
            upscaler.highlights /= compared;
            Report(std::string_view(get_provider()) == upscaler.provider, std::string(upscaler.name) + " runs", get_provider());
            const auto save = [&](const std::string& name, const Buffer& buffer) {
               std::ofstream(std::format("{} {}x{} from {}x{}.half", name, output.width, output.height, render.width, render.height), std::ios::binary).write(reinterpret_cast<const char*>(buffer.data), std::streamsize(output.width) * output.height * 8);
            };
            save(upscaler.name, image);
            if (&upscaler == upscalers.data())
               save("reference", reference);
         }
         std::ranges::nth_element(times, times.begin() + times.size() / 2);
         upscaler.times.push_back(times[times.size() / 2]);
      }
   }
   for (Upscaler& upscaler : upscalers)
   {
      std::ranges::sort(upscaler.times);
      printf("measured | %ux%u from %ux%u | %s | %.3f ms (%.3f to %.3f) | %.0f MB | error %.2f%% | highlights %.3f\n", output.width, output.height, render.width, render.height, upscaler.name, upscaler.times[ROUNDS / 2],
         upscaler.times.front(), upscaler.times.back(), upscaler.memory, upscaler.error * 100., upscaler.highlights);
   }
   fflush(stdout);
}

// Whether all but the marker is FakeUpscaler.cpp's
inline bool IsHelperColor(const Buffer& output, Size size)
{
   const auto* found = reinterpret_cast<const uint16_t*>(output.data);
   for (uint32_t y = 0; y < size.height; y++)
   {
      for (uint32_t x = 0; x < size.width; x++, found += 4)
      {
         if ((x >= MARKER_SIZE || y >= MARKER_SIZE) && (found[0] != XMConvertFloatToHalf(HELPER_COLOR[0]) || found[1] != XMConvertFloatToHalf(HELPER_COLOR[1]) || found[2] != XMConvertFloatToHalf(HELPER_COLOR[2])))
            return false;
      }
   }
   return true;
}

// The upscaler among this process's helpers: its first argument is a process id, the shader compiler's is a word. False when there's none.
inline bool EndUpscaler()
{
   const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
   PROCESSENTRY32W entry = {.dwSize = sizeof(entry)};
   bool ended = false;
   for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
   {
      if (entry.th32ParentProcessID != GetCurrentProcessId() || _wcsicmp(entry.szExeFile, L"Luma-Upscaler.exe") != 0)
         continue;
      const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, entry.th32ProcessID);
      constexpr auto COMMAND_LINE = PROCESSINFOCLASS(60); // ProcessCommandLineInformation
      static const auto query = reinterpret_cast<decltype(&NtQueryInformationProcess)>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess"));
      alignas(UNICODE_STRING) std::array<char, 4096> data = {};
      if (process && query(process, COMMAND_LINE, data.data(), ULONG(data.size()), nullptr) >= 0)
      {
         const auto& text = *reinterpret_cast<const UNICODE_STRING*>(data.data());
         const std::wstring_view command(text.Buffer, text.Length / sizeof(wchar_t));
         const size_t argument = command.find(L"\" ");
         if (argument != command.npos && argument + 2 < command.size() && iswdigit(command[argument + 2]))
            ended = TerminateProcess(process, 9) && WaitForSingleObject(process, 20000) == WAIT_OBJECT_0; // AMD's driver took 8 seconds once
      }
      if (process)
         CloseHandle(process);
   }
   CloseHandle(snapshot);
   return ended;
}

// FakeUpscaler.cpp's in the place of the one that compiled the shaders: Luma starts it at the next present
inline void SwapHelper()
{
   // A running program can't be written, but renamed
   constexpr DWORD REPLACE = MOVEFILE_REPLACE_EXISTING;
   Report(MoveFileExW(L"Luma-Upscaler.exe", L"Real-Upscaler.exe", REPLACE) && MoveFileExW(L"Fake-Upscaler.exe", L"Luma-Upscaler.exe", REPLACE) && EndUpscaler(), "the other helper is in its place");
}

struct HelperRun
{
   double min_gap = 0., max_gap = 0.; // Of the longest frame, in milliseconds
   bool draws = true; // The helper, at some point
   bool returns = true; // It draws at the end
   const char* status = ""; // Of DLSS, at some point
};

// What a helper that `mode` says fails: every frame is a whole image, none takes longer than the limit, and another provider or the game's
// own image stands in until the helper is back
template <typename DrawFrame>
void TestHelper(std::string_view mode, const Buffer& output, const Buffer& reference, Size size, const char* (*get_provider)(), const char* (*get_status)(), DrawFrame&& draw_frame)
{
   const bool is_real = mode == "killed";
   const HelperRun run = mode == "version" ? HelperRun{0., 1000., false, false, "is of another Luma version"}
      : mode == "late"                     ? HelperRun{0., 1000., true, true, "is starting"}
      : mode == "prepare"                  ? HelperRun{0., MAX_FRAME, true, true, "DLSS is being prepared, Luma TAA runs until then"}
      : mode == "preparerefused"           ? HelperRun{0., 1000., false, false, "couldn't draw 640x360 to 1280x720"}
      : mode == "prepareends"              ? HelperRun{0., 1500., false, false, "ended 3 times while it prepared DLSS"}
      : mode == "refuse"                   ? HelperRun{0., 1000., true, false, "couldn't draw 640x360 to 1280x720"}
      : mode == "slow"                     ? HelperRun{900., 2500., true, true, ""}
      : mode.starts_with("hang")           ? HelperRun{REPLY_LIMIT - 100., REPLY_LIMIT + 2000., true, true, "isn't running"}
                                           : HelperRun{0., REPLY_LIMIT + 2000., true, true, is_real ? "is starting" : "isn't running"}; // The driver may take that long to end it
   std::string sequence, wrong, statuses;
   double longest = 0.;
   int helper_frames = 0, frames = 0, drawn = 0;
   bool failed = false, has_status = false, was_ended = false;
   const uint64_t start = GetTickCount64();
   LARGE_INTEGER frequency, before, after;
   QueryPerformanceFrequency(&frequency);
   // Until it's as it must be at the end, for a while
   for (int settled = 0; settled < 30 && GetTickCount64() - start < 40000 + (mode == "prepare" ? HELPER_PREPARE_TIME : 0); frames++)
   {
      const bool reads = mode != "hangpresent" || longest > run.min_gap; // Otherwise only the present waits
      QueryPerformanceCounter(&before);
      draw_frame(reads);
      QueryPerformanceCounter(&after);
      longest = std::max(longest, double(after.QuadPart - before.QuadPart) * 1000. / double(frequency.QuadPart));
      const std::string provider = get_provider(), status = get_status();
      has_status |= status.contains(run.status);
      if (!statuses.contains(status))
         statuses += status + "; ";
      const bool is_helper_active = provider == "DLSS";
      drawn += is_helper_active;
      failed |= drawn > 0 && !is_helper_active;
      char shown = 'D'; // DLSS, without knowing its image
      if (reads)
      {
         const Comparison result = Compare(output, reference, size, size.width, 1.f, 0.f, false);
         // One made without a history is as good as the game's own
         const bool is_image = result.invalid == 0 && result.marker == 0.f && result.error < MAX_OWN_ERROR;
         const bool is_helper = !is_real && IsHelperColor(output, size);
         shown = is_helper ? 'H' : (is_helper_active ? (is_real ? 'D' : 's') : (provider == "None" ? 'n' : 'T'));
         if (!is_helper && !is_image)
            wrong += std::format("frame {} with {}: error {:.2f}%, marker {}, {} invalid{}; ", frames, provider, result.error * 100., result.marker, result.invalid, result.first_invalid);
      }
      helper_frames += shown == 'H' || shown == 'D';
      sequence += shown;
      if (is_real && drawn == 30 && !was_ended)
         was_ended = EndUpscaler();
      const bool must_fail = mode == "die" || mode.starts_with("hang") || is_real;
      const bool is_end = run.returns ? shown == (is_real ? 'D' : 'H') && (!must_fail || failed) && drawn > 40 : !is_helper_active && (failed || !run.draws);
      settled = is_end ? settled + 1 : 0;
      if (!run.draws && (frames < 60 || !has_status))
         settled = 0;
   }
   // Runs of the same letter: H and D are the helper's, s the frame's own color, T Luma TAA, n the game's
   std::string text;
   for (size_t i = 0, next = 0; i < sequence.size(); i = next)
   {
      next = std::min(sequence.find_first_not_of(sequence[i], i), sequence.size());
      text += std::format("{}{} ", sequence[i], next - i);
   }
   const std::string name = "a helper: " + std::string(mode);
   printf("       %s: %s, the longest frame %.0f ms, %s\n", name.c_str(), text.c_str(), longest, statuses.c_str());
   Report(wrong.empty(), name + ", every frame is an image", wrong.substr(0, 1000));
   Report(longest >= run.min_gap && longest < run.max_gap, name + ", the longest frame", std::format("{:.0f} ms", longest));
   Report((helper_frames > 0) == (run.draws && mode != "refuse"), name + ", its images", text);
   Report(sequence.ends_with(run.returns ? (is_real ? "DDDDDDDD" : "HHHHHHHH") : "TTTTTTTT"), name + ", the last frames", text);
   Report(has_status, name + ", the status", statuses);
   Report(!is_real || was_ended, name + ", it was found");
}

// Before the first helper starts
inline void PrepareHelperFiles()
{
   std::filesystem::remove(HELPER_FAILED);
   std::filesystem::remove(HELPER_ASKED);
   std::filesystem::remove(HELPER_RELEASED);
}

// Another provider is chosen while the helper prepares DLSS, which takes longer than the helper keeps unused memory. It has to release it once it can.
// `choose`: of a provider, for the next frame
template <typename Choose, typename DrawFrame>
void TestAbandoned(Choose&& choose, const char* (*get_provider)(), const char* (*get_status)(), DrawFrame&& draw_frame)
{
   const std::string name = "a choice given up while the helper prepares it";
   const auto draw_until = [&](auto&& is_there) {
      const uint64_t start = GetTickCount64();
      while (!is_there() && GetTickCount64() - start < 20000)
         draw_frame();
      return bool(is_there());
   };
   const auto count_releases = [] { return std::filesystem::exists(HELPER_RELEASED) ? std::filesystem::file_size(HELPER_RELEASED) : 0; };
   const bool is_preparing = draw_until([&] { return std::string_view(get_status()).contains("DLSS is being prepared"); });
   Report(is_preparing, name + ", it's at it", get_status());
   choose("Luma TAA");
   Report(draw_until([&] { return count_releases() > 0; }), name + ", it gives back what it has");
   for (int i = 0; i < 2 * RELEASE_FRAMES; i++)
      draw_frame();
   Report(count_releases() == 1, name + ", once", std::to_string(count_releases()));
   choose("DLSS");
   const bool draws = draw_until([&] { return std::string_view(get_provider()) == "DLSS"; });
   Report(draws, name + ", it draws when it's chosen again", get_provider());
   for (int i = 0; i < 2 * RELEASE_FRAMES; i++)
      draw_frame();
   Report(std::string_view(get_provider()) == "DLSS" && count_releases() == 1, name + ", and goes on", get_provider());
}

// What the helper has when the device goes: a draw whose image the queue waits for ("destroy"), or one whose reply Luma waits for ("noreply")
inline bool IsDestroyMode(std::string_view mode)
{
   return mode == "destroy" || mode == "noreply";
}

template <typename DrawFrame, typename Destroy>
void TestDestroyed(std::string_view mode, const char* (*get_provider)(), DrawFrame&& draw_frame, Destroy&& destroy)
{
   const std::string name = "a device destroyed with a draw in the helper: " + std::string(mode);
   const auto wait = [](DWORD limit, auto&& is_there) {
      const uint64_t start = GetTickCount64();
      while (!is_there() && GetTickCount64() - start < limit)
         Sleep(1);
      return bool(is_there());
   };
   const auto is_drawing = [&] {
      draw_frame(true);
      return std::string_view(get_provider()) == "DLSS";
   };
   Report(wait(20000, is_drawing), name + ", it draws before");
   draw_frame(true);
   std::ofstream(HELPER_ASKED) << "asked";
   draw_frame(false); // A present would wait for it
   Report(wait(3000, [] { return std::filesystem::exists(HELPER_FAILED); }), name + ", it has the draw");
   const uint64_t start = GetTickCount64();
   destroy();
   const uint64_t time = GetTickCount64() - start;
   // The queue is idle once the helper was ended for being late. One that owes only its reply isn't waited for.
   const bool is_waited_for = mode == "destroy";
   printf("       %s: %llu ms\n", name.c_str(), time);
   Report(is_waited_for ? time > 3000 && time < 7500 : time < 2500, name + ", the time it takes", std::to_string(time) + " ms");
}
