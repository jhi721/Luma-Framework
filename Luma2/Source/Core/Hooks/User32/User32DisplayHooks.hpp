#pragma once

// Vulkan has no swapchain that owns the display mode: a game that wants a fullscreen of another resolution sets the mode itself. Borderless
// (Display::Swapchain::IsBorderless) keeps the desktop's in its place, as DXGI's swapchains do through their own calls.
namespace Luma {
namespace Hooks {
namespace DisplaySettings {
namespace User32 {
void Install();
// The game asked for a display mode that it was told it got
bool IsModeKept();
} // namespace User32
} // namespace DisplaySettings
} // namespace Hooks
} // namespace Luma
