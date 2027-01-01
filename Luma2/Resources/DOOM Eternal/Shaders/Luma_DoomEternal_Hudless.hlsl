// DOOM Eternal, the final pass a second time without the UI, for frame generation. The same code on the same inputs, so where there is no UI it
// equals the game's image, film grain and dither included. And how much the UI changes each of its pixels, for DLSS-G.
#define HUDLESS 1
#include "Includes/FinalPass.hlsl"

RWTexture2D<float4> Target : register(u0);

[numthreads(8, 8, 1)] void hudless_cs(uint3 id : SV_DispatchThreadID) {
   Target[GetTargetPixel(id)] = float4(FinalPass(id), 1.0);
}

RWTexture2D<float> AlphaTarget : register(u0);

// 0: no UI, the generated frame has the image without it there. Not run for a fullscreen video.
[numthreads(8, 8, 1)] void ui_alpha_cs(uint3 id : SV_DispatchThreadID) {
   const float4 gui = SampleGui(GetOutputUV(id), false);
   float alpha = max(gui.a, 1.0 / 255.0); // The least that the target's 8 bits keep, for UI that only adds a little light
   if (LumaSettings.DisplayMode != 0)
   {
      // Light that is added weighs more in PQ. The codes and not the linear light that the final pass blends: they are closer to PQ.
      alpha = max(alpha, max3(gui.rgb));
   }
   AlphaTarget[GetTargetPixel(id)] = any(gui > 0.0) ? alpha : 0.0;
}
