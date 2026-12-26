#pragma once

#include <functional>
#include <string>
#include <string_view>

#include <Windows.h>
#include <wrl/wrappers/corewrappers.h>

// Luma-Upscaler.exe, the x64 helper of 32-bit games: the upscalers' and frame generation's SDKs are x64 only
namespace Luma::System::UpscalerProcess {
using Handle = Microsoft::WRL::Wrappers::HandleT<Microsoft::WRL::Wrappers::HandleTraits::HANDLETraits>;

inline constexpr const wchar_t* NAME = L"Luma-Upscaler.exe"; // Next to Luma's dll

// In a job that ends it with the game, even when that crashes while the helper is inside a driver call and can't see it. False when Windows can't
// start it. `caller`: what the lines of the log begin with.
bool Start(std::wstring_view arguments, std::string_view caller, Handle& process, Handle& job);

// Waits for the end of one that was asked to leave, on a thread of Windows's: the game's would stall for as long as the helper's driver takes. It's terminated
// after `timeout_ms`. `release` runs and is destroyed once it's gone, or at once without a process, so it can hold what the helper may use until then, as the
// handles whose values it was given. Luma's dll stays loaded until then. When the game exits first, the job ends the helper.
void End(Handle process, Handle job, DWORD timeout_ms, std::string_view caller, std::move_only_function<void()> release);

// Whether one that `caller` ended is still there, `release` included: at most `timeout_ms` and what Windows then takes. Each has a device and an SDK, so the
// next should wait for it.
bool IsEnding(std::string_view caller);
} // namespace Luma::System::UpscalerProcess
