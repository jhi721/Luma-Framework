#pragma once

#include <Windows.h>

namespace Luma {
namespace UI {
// The detached overlay's OS windows, on a thread of their own that always answers Windows. Owned by the presenting thread, they would only
// answer while the game presents: a game that stops presenting to handle a lost focus, then minimizes or activates its window, waits for
// their answer forever.
namespace PlatformWindows {
// With the UI lock held, right after ImGui_ImplWin32_Init with viewports enabled. False: no thread, viewports must stay off.
bool Start();
// With the UI lock held, after ImGui_ImplWin32_Shutdown, which still destroys the windows through the thread
void Stop();

// Brings a window to the front with the keyboard focus. Doesn't wait: the activation can need the game's window thread.
void Activate(HWND window);
} // namespace PlatformWindows
} // namespace UI
} // namespace Luma
