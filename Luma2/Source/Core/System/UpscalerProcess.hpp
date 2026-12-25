#pragma once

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
} // namespace Luma::System::UpscalerProcess
