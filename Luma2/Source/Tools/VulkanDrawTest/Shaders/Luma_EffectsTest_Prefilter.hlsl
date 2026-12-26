// A game's own bright pass, with constants of the game's: Effects.cpp
#include "Includes/Core/Common.hlsl"

cbuffer Prefilter : register(b4) { float4 prefilter; }

#define LUMA_BLOOM_THRESHOLD_FUNCTION(color) (max(color - prefilter.x, 0.0) * prefilter.yzw)
#include "Core/Luma_Bloom.hlsl"
