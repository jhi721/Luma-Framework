// Mass Effect 2 (2010) finish for material-less frames (squad, galaxy map). It reads a copy of the uber's output, already
// display-mapped and encoded, and finishes it as the material finishes its canvas, with the UI pre-scale and the dither.
#include "Luma_ME2_Tonemap.hlsl"

float4 display_map_ps(float4 pos : SV_Position) : SV_Target
{
   float4 c = MatSceneTexture.Load(int3(pos.xy, 0));
#if TONEMAP_TYPE >= 1
   c.rgb = FinishME2Canvas(c.rgb, pos.xy * LumaSettings.SwapchainInvSize, true);
#endif
   return c;
}
