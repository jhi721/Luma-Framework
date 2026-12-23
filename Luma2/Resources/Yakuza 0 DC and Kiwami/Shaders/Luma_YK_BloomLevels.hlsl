// The shared fp16 pyramidal bloom in place of the vanilla glow pyramid (glow_pass1). Its input is glow_pass0's level with the glow_pass2 weights
// folded in ("fold_ps" in Luma_YK_Bloom.hlsl). The game's threshold, if any, is already in that level, so there is none here.
#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) (color)

#include "Includes/Effects/Bloom.hlsl"

// The levels accumulate at half of each: the blend reads the factor from the source's alpha
float4 bloom_accumulate_ps(float4 position : SV_Position, float2 texcoord : TEXCOORD) : SV_Target
{
   return float4(bloom_upsample_ps(position, texcoord).rgb, 0.5);
}
