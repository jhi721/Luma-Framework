// Wolfenstein: Youngblood, the final pass as a pixel shader. The hashes are the same shader of the game's sets.
#include "Includes/FinalPass.hlsl"

float4 main(float4 position : SV_Position) : SV_Target0
{
   return float4(FinalPass(position.xy), 1.0);
}
