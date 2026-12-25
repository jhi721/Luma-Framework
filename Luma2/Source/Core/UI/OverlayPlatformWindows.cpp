#include "UI/OverlayPlatformWindows.hpp"

#include <algorithm>
#include <deque>

#include <imgui.h>
#include <backends/imgui_impl_win32.h>

#include "Hooks/HookScope.hpp"
#include "Log/Log.hpp"
#include "UI/Overlay.hpp"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

namespace Luma {
namespace UI {
namespace PlatformWindows {
namespace {
constexpr UINT MESSAGE_INVOKE = WM_APP;
constexpr UINT MESSAGE_ACTIVATE = WM_APP + 1;
constexpr UINT MESSAGE_QUIT = WM_APP + 2;
constexpr UINT_PTR RETRY_TIMER = 1;
constexpr wchar_t HOST_CLASS[] = L"Luma Overlay Windows";
// A window's ImGuiViewportFlags, as its messages can't read the viewport without the UI lock
constexpr wchar_t FLAGS_PROPERTY[] = L"LumaViewportFlags";

struct Message
{
   HWND window;
   UINT message;
   WPARAM wparam;
   LPARAM lparam;
};

struct Invocation
{
   void (*function)(void* data);
   void* data;
};

// The Win32 backend's own functions
struct Backend
{
   decltype(ImGuiPlatformIO::Platform_CreateWindow) create = nullptr;
   decltype(ImGuiPlatformIO::Platform_DestroyWindow) destroy = nullptr;
   decltype(ImGuiPlatformIO::Platform_ShowWindow) show = nullptr;
   decltype(ImGuiPlatformIO::Platform_UpdateWindow) update = nullptr;
   decltype(ImGuiPlatformIO::Platform_SetWindowPos) set_position = nullptr;
   decltype(ImGuiPlatformIO::Platform_SetWindowSize) set_size = nullptr;
   decltype(ImGuiPlatformIO::Platform_SetWindowTitle) set_title = nullptr;
   decltype(ImGuiPlatformIO::Platform_SetWindowAlpha) set_alpha = nullptr;
};

// Under the UI lock
HANDLE thread = nullptr;
HWND host = nullptr;
Backend backend;

// The windows' thread only
std::deque<Message> messages;

HWND GetWindow(const ImGuiViewport* viewport)
{
   return static_cast<HWND>(viewport->PlatformHandleRaw);
}

// Hands the messages to ImGui. The UI lock is only tried: the presenting thread can hold it while it waits for this one ("Invoke").
// What is left goes with the next message or the timer.
void ForwardMessages()
{
   if (messages.empty())
      return;
   std::unique_lock lock = TryLock();
   if (!lock)
   {
      SetTimer(host, RETRY_TIMER, USER_TIMER_MINIMUM, nullptr);
      return;
   }
   // The handler can send more messages here (the mouse capture's)
   while (!messages.empty())
   {
      const Message message = messages.front();
      messages.pop_front();
      if (!ImGui::GetCurrentContext())
         continue;
      ImGuiViewport* const viewport = ImGui::FindViewportByPlatformHandle(message.window);
      if (!viewport)
         continue;
      ImGui_ImplWin32_WndProcHandler(message.window, message.message, message.wparam, message.lparam);
      // As the backend's window procedure
      viewport->PlatformRequestClose |= message.message == WM_CLOSE;
      viewport->PlatformRequestMove |= message.message == WM_MOVE;
      viewport->PlatformRequestResize |= message.message == WM_SIZE;
   }
}

bool IsForwarded(UINT message)
{
   switch (message)
   {
   case WM_CLOSE:
   case WM_MOVE:
   case WM_SIZE:
   case WM_SETFOCUS:
   case WM_KILLFOCUS:
   case WM_SETCURSOR:
   case WM_MOUSELEAVE:
   case WM_NCMOUSEMOVE:
   case WM_NCMOUSELEAVE:
   case WM_DEVICECHANGE:
   case WM_DISPLAYCHANGE:
   case WM_SETTINGCHANGE:
   case WM_INPUTLANGCHANGE: return true;
   }
   return (message >= WM_KEYFIRST && message <= WM_KEYLAST) || (message >= WM_MOUSEFIRST && message <= WM_MOUSELAST);
}

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   if (IsForwarded(message))
   {
      messages.push_back({window, message, wparam, lparam});
      ForwardMessages();
   }
   // What the backend's window procedure answers
   const auto flags = ImGuiViewportFlags(reinterpret_cast<INT_PTR>(GetPropW(window, FLAGS_PROPERTY)));
   switch (message)
   {
   case WM_CLOSE: return 0; // ImGui destroys it
   case WM_SETCURSOR:
      if (LOWORD(lparam) == HTCLIENT)
         return TRUE;
      break;
   case WM_NCHITTEST:
      if (flags & ImGuiViewportFlags_NoInputs)
         return HTTRANSPARENT;
      break;
   case WM_MOUSEACTIVATE:
      if (flags & ImGuiViewportFlags_NoFocusOnClick)
         return MA_NOACTIVATE;
      break;
   case WM_DPICHANGED:
   {
      const RECT& rect = *reinterpret_cast<const RECT*>(lparam);
      SetWindowPos(window, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, SWP_NOZORDER | SWP_NOACTIVATE);
      return 0;
   }
   }
   return DefWindowProcW(window, message, wparam, lparam);
}

LRESULT CALLBACK HostProcedure(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
   switch (message)
   {
   case MESSAGE_INVOKE:
   {
      const Invocation& invocation = *reinterpret_cast<const Invocation*>(lparam);
      invocation.function(invocation.data);
      return 0;
   }
   case MESSAGE_ACTIVATE:
   {
      const HWND target = reinterpret_cast<HWND>(wparam);
      BringWindowToTop(target);
      SetForegroundWindow(target);
      SetFocus(target);
      return 0;
   }
   case MESSAGE_QUIT:
      DestroyWindow(window);
      PostQuitMessage(0);
      return 0;
   case WM_TIMER:
      KillTimer(window, RETRY_TIMER);
      ForwardMessages();
      return 0;
   }
   return DefWindowProcW(window, message, wparam, lparam);
}

DWORD WINAPI Run(void* ready)
{
   SetThreadDescription(GetCurrentThread(), L"Luma Overlay Windows");
   // Its own calls aren't the game's
   Hooks::Scope::Guard scope;
   const HINSTANCE instance = GetModuleHandleW(nullptr);
   const WNDCLASSW window_class = {.style = 0, .lpfnWndProc = &HostProcedure, .hInstance = instance, .lpszClassName = HOST_CLASS};
   RegisterClassW(&window_class);
   host = CreateWindowExW(0, HOST_CLASS, nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, instance, nullptr);
   const bool created = host != nullptr;
   SetEvent(ready);
   MSG message;
   while (created && GetMessageW(&message, nullptr, 0, 0) > 0)
   {
      TranslateMessage(&message);
      DispatchMessageW(&message);
   }
   messages.clear();
   UnregisterClassW(HOST_CLASS, instance);
   return 0;
}

// Runs the function on the windows' thread and waits for it. That thread never waits for the UI lock, which the caller holds.
template <typename F>
void Invoke(F function)
{
   Invocation invocation = {[](void* data) { (*static_cast<F*>(data))(); }, &function};
   SendMessageW(host, MESSAGE_INVOKE, 0, reinterpret_cast<LPARAM>(&invocation));
}

void SetFlagsProperty(const ImGuiViewport* viewport)
{
   SetPropW(GetWindow(viewport), FLAGS_PROPERTY, reinterpret_cast<HANDLE>(INT_PTR(viewport->Flags)));
}

void CreatePlatformWindow(ImGuiViewport* viewport)
{
   Invoke([&] {
      backend.create(viewport);
      if (!GetWindow(viewport))
         return;
      SetFlagsProperty(viewport);
      SetWindowLongPtrW(GetWindow(viewport), GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WindowProcedure));
   });
}

void DestroyPlatformWindow(ImGuiViewport* viewport)
{
   Invoke([&] {
      const HWND window = GetWindow(viewport);
      if (window)
         RemovePropW(window, FLAGS_PROPERTY);
      backend.destroy(viewport);
      std::erase_if(messages, [&](const Message& message) { return message.window == window; });
   });
}

void ShowPlatformWindow(ImGuiViewport* viewport)
{
   const ImGuiViewportFlags flags = viewport->Flags;
   viewport->Flags |= ImGuiViewportFlags_NoFocusOnAppearing;
   Invoke([&] { backend.show(viewport); });
   viewport->Flags = flags;
   if (!(flags & ImGuiViewportFlags_NoFocusOnAppearing))
      Activate(GetWindow(viewport));
}

void SetPlatformWindowFocus(ImGuiViewport* viewport)
{
   Activate(GetWindow(viewport));
}

void UpdatePlatformWindow(ImGuiViewport* viewport)
{
   Invoke([&] {
      SetFlagsProperty(viewport);
      backend.update(viewport);
   });
}

// Windows keeps a window with a title bar within the screen. ImGui drops what a window reports while it's made, so it would go on with the size
// it asked for: it's told in the next frame.
void SetPlatformWindowSize(ImGuiViewport* viewport, ImVec2 size)
{
   Invoke([&] {
      backend.set_size(viewport, size);
      RECT client = {};
      if (GetClientRect(GetWindow(viewport), &client) && (client.right != LONG(size.x) || client.bottom != LONG(size.y)))
      {
         messages.push_back({GetWindow(viewport), WM_SIZE, SIZE_RESTORED, MAKELPARAM(client.right, client.bottom)});
         ForwardMessages();
      }
   });
}

// The backend's function on the windows' thread
template <auto FUNCTION, typename... Args>
void Forward(ImGuiViewport* viewport, Args... args)
{
   Invoke([&] { (backend.*FUNCTION)(viewport, args...); });
}
} // namespace

bool Start()
{
   const HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
   if (!ready)
      return false;
   thread = CreateThread(nullptr, 0, &Run, ready, 0, nullptr);
   if (thread)
      WaitForSingleObject(ready, INFINITE);
   CloseHandle(ready);
   if (!host)
   {
      Log::Warning("UI: no thread for the detached overlay's windows");
      Stop();
      return false;
   }
   ImGuiPlatformIO& platform_io = ImGui::GetPlatformIO();
   backend = {
      .create = platform_io.Platform_CreateWindow,
      .destroy = platform_io.Platform_DestroyWindow,
      .show = platform_io.Platform_ShowWindow,
      .update = platform_io.Platform_UpdateWindow,
      .set_position = platform_io.Platform_SetWindowPos,
      .set_size = platform_io.Platform_SetWindowSize,
      .set_title = platform_io.Platform_SetWindowTitle,
      .set_alpha = platform_io.Platform_SetWindowAlpha,
   };
   platform_io.Platform_CreateWindow = &CreatePlatformWindow;
   platform_io.Platform_DestroyWindow = &DestroyPlatformWindow;
   platform_io.Platform_ShowWindow = &ShowPlatformWindow;
   platform_io.Platform_SetWindowFocus = &SetPlatformWindowFocus;
   platform_io.Platform_UpdateWindow = &UpdatePlatformWindow;
   platform_io.Platform_SetWindowPos = &Forward<&Backend::set_position, ImVec2>;
   platform_io.Platform_SetWindowSize = &SetPlatformWindowSize;
   platform_io.Platform_SetWindowTitle = &Forward<&Backend::set_title, const char*>;
   platform_io.Platform_SetWindowAlpha = &Forward<&Backend::set_alpha, float>;
   return true;
}

void Stop()
{
   if (!thread)
      return;
   if (host)
      SendMessageW(host, MESSAGE_QUIT, 0, 0);
   WaitForSingleObject(thread, INFINITE);
   CloseHandle(thread);
   thread = nullptr;
   host = nullptr;
   backend = {};
}

void Activate(HWND window)
{
   PostMessageW(host, MESSAGE_ACTIVATE, reinterpret_cast<WPARAM>(window), 0);
}
} // namespace PlatformWindows
} // namespace UI
} // namespace Luma
