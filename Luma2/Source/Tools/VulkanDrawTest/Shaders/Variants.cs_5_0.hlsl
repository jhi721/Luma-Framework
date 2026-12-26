// Run.py's copies have the hashes of the game's ReplacedCS and SharedCS in their names
#include "Includes/Core/Common.hlsl"

RWStructuredBuffer<uint> result : register(u0);

[numthreads(1, 1, 1)] void main() { result[0] = LumaSettings.GamePaperWhiteNits > 0.0 ? 2 : 0; }
