// The shaders of Dxvk9SrTest.cpp, which compiles them: those of Scene.hlsl for D3D9

#include "Surface.hlsl"

float4 frame : register(c0); // The target's size, and the jitter of the samples in its pixels
float4 scene : register(c1); // The time in frames, and what isn't 0 for another scene
float4 marker : register(c2);
sampler2D source : register(s0);

float4 FullscreenVS(float4 position : POSITION) : POSITION { return position; }

// The first pixel of D3D9 is at 0
void ScenePS(float2 position : VPOS, out float4 color : COLOR0, out float4 motion : COLOR1, out float depth : DEPTH)
{
   const Surface surface = GetSurface((position + 0.5 + frame.zw) / frame.xy, scene.x, scene.y);
   color = float4(surface.color, 1.0);
   motion = float4(-surface.velocity, 0.0, 0.0);
   depth = surface.depth;
}

float4 ReferencePS(float2 position : VPOS) : COLOR0
{
   float3 color = 0.0;
   [loop] for (float y = 0.5; y < 8.0; y++)
   {
      [loop] for (float x = 0.5; x < 8.0; x++)
         color += GetSurface((position + float2(x, y) / 8.0) / frame.xy, scene.x, scene.y).color;
   }
   return float4(color / 64.0, 1.0);
}

float4 TaaPS(float2 position : VPOS) : COLOR0 { return tex2Dlod(source, float4((position + 0.5) / frame.xy, 0.0, 0.0)); }

float4 MarkerPS() : COLOR0 { return marker + tex2Dlod(source, 0.0).a; }
