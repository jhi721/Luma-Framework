// DOOM Eternal, "binkyuvadditive", the videos that are added to the UI: loading tips, weapon mods. In full range, see the include.
#include "Includes/Video.hlsl"

float4 main([[vk::location(0)]] float4 tint : COLOR0, [[vk::location(2)]] float4 uv : TEXCOORD2) : SV_Target0
{
   return float4(ShadeVideo(tint, uv.xy).rgb, 0.0001); // The game's alpha
}
