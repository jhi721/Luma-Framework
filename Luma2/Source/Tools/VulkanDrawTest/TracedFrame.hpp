#pragma once

#include <cstdint>
#include <functional>
#include <string>

// The last frame the dev tools captured, for the apps with the module of Main.cpp
struct TracedFrame
{
   uint64_t captures = 0; // Finished so far
   uint32_t presents = 0;
   uint32_t compositions = 0;
   bool ends_with_composition = false; // The last call before the present
   uint32_t seeds = 0; // Calls that taught Luma a seed's image
   uint32_t propagated = 0; // And the next images of a chain
};

// LumaTrace: asks for a capture, or only tells. Returns whether one is being made, never in Publishing builds, which have none.
using TraceFunction = bool (*)(bool request, TracedFrame* last);

// Presents until a frame is being captured
inline bool StartTrace(TraceFunction trace, const std::function<void()>& present, TracedFrame& last)
{
   trace(true, &last);
   bool is_capturing = false;
   for (int i = 0; i < 10 && !is_capturing; i++) // Command buffers can be recorded some frames ahead
   {
      present();
      is_capturing = trace(false, &last);
   }
   return is_capturing;
}

// Captures one frame, with `inside` in it before its present. Returns what is wrong with it: it has to end once, with that present.
inline std::string CheckTracedFrame(TraceFunction trace, const std::function<void()>& present, uint32_t compositions, const std::function<void()>& inside = nullptr)
{
   TracedFrame before, ended, later;
   if (!StartTrace(trace, present, before))
      return "no capture starts";
   if (inside)
      inside();
   present();
   const bool is_open = trace(false, &ended);
   for (int i = 0; i < 4; i++)
      present();
   trace(false, &later);
   if (is_open || ended.captures != before.captures + 1 || later.captures != ended.captures)
      return "the capture ended " + std::to_string(ended.captures - before.captures) + " times, later " + std::to_string(later.captures - ended.captures) + " times more";
   if (ended.presents != 1 || ended.compositions != compositions || ended.ends_with_composition != (compositions > 0))
      return "it has " + std::to_string(ended.presents) + " presents and " + std::to_string(ended.compositions) + " compositions, " + (ended.ends_with_composition ? "one" : "none") + " at its end";
   return "";
}
