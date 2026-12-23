// Persona 4 Golden - "sprite_f", the 2D sprites. It draws the UI, in-world 2D, and two additive full screen draws of the previous frame's
// final target (Final's output with the UI) into the scene, which are the game's motion blur.
// The math is vanilla. The RGBA8 targets of the game clamped the output, so we do it here.
#include "Includes/Common.hlsl"

cbuffer psConstant3 : register(b2)
{
   float3 uRGB : packoffset(c0);
   float tmp : packoffset(c0.w);
   float4 uFlags : packoffset(c1);
   float4 uRGBcol : packoffset(c2);
}

SamplerState smpAlbedo : register(s0);
Texture2D<float4> texAlbedo : register(t0);
Texture2D<float4> feedbackDelta : register(t1); // Final's SV_TARGET1 of the previous frame, for SPRITE_FEEDBACK_DELTA and SPRITE_FEEDBACK_MOTION_BLUR
Texture2D<float4> previousCanvas : register(t2); // Final's SV_TARGET3 of the previous frame, for SPRITE_FEEDBACK_MOTION_BLUR
Texture2D<float4> sceneCopy : register(t3); // The scene under this draw (or the antialiased scene it was written from), for SPRITE_FEEDBACK_MOTION_BLUR
// With SpriteUIFeedbackOnly (SPRITE_FEEDBACK_MOTION_BLUR only, for frame generation) the draw returns only what the last frame's UI adds to the feedback
Texture2D<float4> hudlessCanvas : register(t4); // The previous frame's final target from before the UI, without the UI's own feedback
Texture2D<float4> canvasBeforeUI : register(t5); // The same, with it
Texture2D<float4> uiEcho : register(t6); // The UI's own feedback in it, and in alpha the share that the sprites between Final and the UI left of it

// The vertex color times the texture, then the contrast some sprites carry
float3 GetSpriteColor(float3 vertex_color, float3 albedo)
{
   const float3 color = vertex_color * albedo;
   return uRGBcol.w > 0.0 ? ((color - 0.5) * uRGBcol.rgb * 1.1 + 0.5) : color;
}

// Takes the UI paper white pre-scale out of the previous frame's final target
float3 RemovePreScale(float3 canvas)
{
   const float pre_scale = GetUIPaperWhitePreScale(LumaSettings.GamePaperWhiteNits, LumaSettings.UIPaperWhiteNits, true);
   return linear_to_gamma(gamma_to_linear(max(canvas, 0.0)) / pre_scale);
}

// Gives the game's motion blur the same length in time at any frame rate, or removes it. Returns the texture color to use, and an offset to
// add to the sprite's output.
// The feedback is an exponential average toward "still_canvas", the canvas that a still scene would settle on (a frame is this
// draw, Final's contrast, then the color layer and the UI, which we take from last frame: "layers"). It keeps "gain" of the previous frame,
// so on average a trail is gain / (1 - gain) frames long.
// FrameTimeRatio is the frame time in reference frames. We keep the share of the previous frame that gives the same average length in
// time, by moving the texture away from "still_canvas". At 1 this matches vanilla, and with a huge value nothing is kept, so
// there's no blur.
float3 GetTimedFeedback(float3 unclipped_canvas, float3 layers, float3 scene, float contrast, float4 color, out float3 feedback_offset)
{
   // The fixed point of a frame: still = clip(clip((scene + clip(slope * still + offset) * alpha - 0.5) * contrast + 0.5) + layers).
   // Without the clips it's linear, and the clips only bound it to the results of a frame for a sprite color of 0 and of 1.
   const float alpha = saturate(color.a);
   const float3 offset = GetSpriteColor(color.rgb, 0.0);
   const float3 slope = GetSpriteColor(color.rgb, 1.0) - offset;
   const float3 low = saturate(saturate((scene - 0.5) * contrast + 0.5) + layers);
   const float3 high = saturate(saturate((scene + alpha - 0.5) * contrast + 0.5) + layers);
   const float3 settled = ((scene + offset * alpha - 0.5) * contrast + 0.5 + layers) / (1.0 - min(slope * alpha * contrast, 0.99));
   const float3 still_canvas = clamp(settled, low, high);
   const float gain = min(color.a * contrast, 0.99);
   feedback_offset = (saturate(unclipped_canvas) - still_canvas) / (gain + (1.0 - gain) * LumaData.GameData.FrameTimeRatio); // The share we keep / gain
   return still_canvas;
}

void main(
   float4 v0 : COLOR0,
   float2 uv : TEXCOORD0,
   float2 in_v1_zw : TEXCOORD1,
   float4 position : SV_Position,
   out float4 o0 : SV_TARGET0)
{
   float4 color = float4((v0.rgb - 0.5) * uRGB + 0.5, v0.a);
   float4 albedo = 1.0;
   float3 feedback_offset = 0.0;
   float3 hudless_albedo = 0.0;
   float3 hudless_offset = 0.0;
   if (in_v1_zw.x == 0.0)
   {
      albedo = texAlbedo.Sample(smpAlbedo, uv);
      // SpriteMode is set if the texture is the previous frame's final target (see Main.cpp). We bring it back to the vanilla 8 bit
      // canvas, or Luma's changes would compound frame over frame.
      // First we remove the UI paper white pre-scale. Then, with SPRITE_FEEDBACK_DELTA, the display map and the user's grade, by adding the
      // delta Final wrote. That is exact where only the scene or additive sprites show, and opaque UI covers its own error. Finally we clip
      // as vanilla.
      if (LumaData.GameData.SpriteMode != 0)
      {
         albedo.rgb = RemovePreScale(albedo.rgb);
         if (LumaData.GameData.SpriteMode == CB::SPRITE_FEEDBACK_DELTA)
         {
            albedo.rgb += feedbackDelta.Sample(smpAlbedo, uv).rgb;
         }
         else if (LumaData.GameData.SpriteMode == CB::SPRITE_FEEDBACK_MOTION_BLUR)
         {
            const float4 delta = feedbackDelta.Sample(smpAlbedo, uv);
            const float3 layers = albedo.rgb + delta.rgb - previousCanvas.Sample(smpAlbedo, uv).rgb;
            const float3 scene = sceneCopy.Load(int3(position.xy, 0)).rgb;
            [branch] if (LumaData.GameData.SpriteUIFeedbackOnly != 0)
            {
               const float3 ui = albedo.rgb - RemovePreScale(canvasBeforeUI.Sample(smpAlbedo, uv).rgb);
               const float3 hudless_canvas = RemovePreScale(hudlessCanvas.Sample(smpAlbedo, uv).rgb) + delta.rgb;
               // The sprites that covered a part of the UI's feedback have that part in "layers", as negative
               const float4 echo = uiEcho.Sample(smpAlbedo, uv);
               const float3 covered_echo = echo.rgb * RemovePreScale(1.0) * ((1.0 - echo.a) / max(echo.a, 0.001));
               hudless_albedo = saturate(GetTimedFeedback(hudless_canvas, layers - ui + covered_echo, scene, delta.a, color, hudless_offset));
            }
            albedo.rgb = GetTimedFeedback(albedo.rgb + delta.rgb, layers, scene, delta.a, color, feedback_offset);
         }
         albedo.rgb = saturate(albedo.rgb);
      }
   }
   const float3 hudless_color = GetSpriteColor(color.rgb, hudless_albedo);
   color.rgb = GetSpriteColor(color.rgb, albedo.rgb);
   color.a *= albedo.a;
   if (uFlags.y == 1.0 && color.a == 0.0)
      discard;
   // SPRITE_ZERO_FLOOR is the second draw of a subtracting sprite, with a MAX blend, so that the target doesn't go below 0 (see Main.cpp)
   o0 = LumaData.GameData.SpriteMode == CB::SPRITE_ZERO_FLOOR ? 0.0 : saturate(color);
   // This can be negative, as above the reference frame rate the current frame weighs less than in vanilla
   o0.rgb += feedback_offset;
   if (LumaData.GameData.SpriteMode == CB::SPRITE_FEEDBACK_MOTION_BLUR && LumaData.GameData.SpriteUIFeedbackOnly != 0)
   {
      o0.rgb -= saturate(hudless_color) + hudless_offset;
   }
}
