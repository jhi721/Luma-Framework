// Run.py's copy has the hash of the game's MotionLumaPS in its name
#include "Includes/Core/Common.hlsl"

float4 main() : SV_Target0 { return LumaSettings.GamePaperWhiteNits > 0.0 ? 0.75 : 0.0; }
