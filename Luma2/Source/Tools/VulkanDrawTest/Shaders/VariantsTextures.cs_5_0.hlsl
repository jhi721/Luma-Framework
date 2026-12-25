// Run.py's copy has the hash of the game's TexturesCS in its name
#include "Luma_VariantsTest_Textures.hlsl"

RWStructuredBuffer<uint> result : register(u0);

[numthreads(1, 1, 1)] void main() { result[0] = CheckTextures(); }
