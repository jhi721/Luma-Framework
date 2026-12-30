// DOOM Eternal, "binkyuv", the videos: the fullscreen ones, and in the UI. In full range, see the include.
#include "Includes/Video.hlsl"

float4 main([[vk::location(0)]] float4 tint : COLOR0, [[vk::location(2)]] float4 uv : TEXCOORD2) : SV_Target0
{
   float4 color = ShadeVideo(tint, uv.xy);
   color.a = saturate(color.a);
   color.rgb *= color.a;
   return color;
}
