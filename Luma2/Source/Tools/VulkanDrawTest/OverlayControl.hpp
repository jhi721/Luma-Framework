#pragma once

#include <cstdint>

#include <Windows.h>

// What the module's on_create_swapchain changes, besides the buffer count
enum class SwapchainEdit : uint8_t
{
   None,
   SameCount, // Without the image more that the module asks for
   Tearing,
   NoTearing,
   Windowed,
   Refused, // All that Vulkan has no way for
};

// Of luma_status
struct OutputState
{
   uint32_t game_width = 0;
   uint32_t real_width = 0;
   bool borderless = false;
   bool game_fullscreen = false;
   uint32_t display_mode = 0; // LumaSettings: 0 SDR, 1 HDR, 2 SDR on HDR
   float paper_white_nits = 0.f;
};

// The overlay of the test's module (Main.cpp), for an app
struct OverlayControl
{
   struct State
   {
      HWND window = nullptr; // Its own
      bool open = false;
      bool detach = false; // The setting
      bool blocks = false; // The app's input
   };

   // False when the module isn't this test's
   bool Load(HMODULE luma)
   {
      set = reinterpret_cast<int (*)(bool, float)>(GetProcAddress(luma, "LumaOverlaySet"));
      detach = reinterpret_cast<void (*)(bool)>(GetProcAddress(luma, "LumaOverlayDetach"));
      get = reinterpret_cast<HWND (*)(bool*, bool*, bool*)>(GetProcAddress(luma, "LumaOverlayGet"));
      set_size = reinterpret_cast<void (*)(int, int)>(GetProcAddress(luma, "LumaOverlaySetSize"));
      return set && detach && get && set_size;
   }

   State Get() const
   {
      State state;
      state.window = get(&state.open, &state.detach, &state.blocks);
      return state;
   }

   HWND GetWindow() const { return Get().window; }

   int (*set)(bool open, float paper_white) = nullptr; // How many frames its window has had
   void (*detach)(bool detach) = nullptr;
   void (*set_size)(int width, int height) = nullptr; // Of its window when it's next attached

private:
   HWND (*get)(bool* open, bool* detach, bool* blocks) = nullptr;
};
