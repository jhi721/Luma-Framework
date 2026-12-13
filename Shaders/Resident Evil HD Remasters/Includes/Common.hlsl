// Always include this instead of the global "Common.hlsl" if you made any changes to the game shaders/cbuffers

// Define the game custom cbuffer structs
#include "GameCBuffers.hlsl"
// Global common
#include "../../Includes/Common.hlsl"
// Game specific settings
#include "Settings.hlsl"

// Finite and above 0. NaN fails every ordered comparison and fxc can't fold these (Shaders/AGENTS.md); for computed values only: a
// raw constant buffer read needs the bit tests.
bool IsFinitePositive(float x)
{
   return x > 0.0 && x <= FLT_MAX;
}

// The game's encoding of S, a 2.0 power (the materials write sqrt, every post pass decodes x²), mirrored so negative fp16 values
// survive the round trip
float3 DecodeScene(float3 encoded)
{
   return encoded * abs(encoded);
}
float3 EncodeScene(float3 scene)
{
   return sign(scene) * sqrt(abs(scene));
}