// The scene before the world-space HUD, as "ps_render_fb" would present it: the HUD-less image of the frame generation, drawn by main.cpp with
// "DrawFullscreenPassD3D12()" (b0: the target's width and height, then the constants below).

// For its functions only: Luma's cbuffers aren't in this pass' root signature, nothing here reads them
#include "Includes/PostOutput.hlsl"

Texture2D<float4> scene : register(t0);
SamplerState linear_sampler : register(s0);

cbuffer FrameGenerationSceneConstants : register(b0)
{
   float2 size;
   // "c_ps_user[0].xyz" of "ps_render_fb". Apart, as a float3 would start at the next register.
   float render_fb_scale;
   float render_fb_offset;
   float render_fb_power;
   float peak; // In UI paper whites, 0 in SDR
   float ui_paper_white_nits;
   float dithering;
   float frame_index;
}

// Resampled as the game's copy into its output size target
float4 main(float4 position : SV_Position) : SV_Target
{
   const float2 uv = position.xy / size;
   float3 color = YKR_RenderFBInput(scene.SampleLevel(linear_sampler, uv, 0)).rgb;
   color = YKR_LimitToPeak(pow(max(color * render_fb_scale + render_fb_offset, 0.0), render_fb_power), peak);
   [branch] if (dithering > 0.5)
   {
      // The same noise as the frame's
      ApplyOutputDithering(color, YKR_DitherUV(uv, size), true, peak > 0.0, ui_paper_white_nits, uint(frame_index));
   }
   return float4(color, 1.0);
}
