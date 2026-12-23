// The canvas from before the UI, without what the feedback draw added of the last frame's UI, for frame generation (see "MarkUIStart" in
// Main.cpp)

Texture2D<float4> canvas : register(t0);
Texture2D<float4> uiEcho : register(t1); // Final's SV_TARGET4

float4 main(float4 position : SV_Position) : SV_Target0
{
   const int3 pixel = int3(position.xy, 0);
   const float4 color = canvas.Load(pixel);
   return float4(color.rgb - uiEcho.Load(pixel).rgb, color.a);
}
