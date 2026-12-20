// The shared fp16 pyramidal bloom in place of the vanilla glow pyramid (glow_pass1). Its input is glow_pass0's level with the glow_pass2 weights
// folded in ("fold_ps" in Luma_YK_Bloom.hlsl). The game's threshold, if any, is already in that level, so there is none here.
#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) (color)

#include "../Includes/Bloom.hlsl"
