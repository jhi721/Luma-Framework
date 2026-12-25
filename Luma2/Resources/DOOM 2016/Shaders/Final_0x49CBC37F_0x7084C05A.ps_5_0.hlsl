// DOOM (2016), the final pass. The second hash is the same shader of the game's AMD set.
#define COMPUTE 0
#include "Includes/FinalPass.hlsl"

float4 main(float4 position : SV_Position) : SV_Target0
{
   return float4(FinalPass(position.xy), 1.0);
}
