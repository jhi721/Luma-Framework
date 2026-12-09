// Medal of Honor: Airborne game-local Common. Include it first, in place of "../Includes/Common.hlsl": it defines
// "LUMA_GAME_CB_STRUCTS" (in "GameCBuffers.hlsl") before any shared header pulls "Settings.hlsl", so
// LumaSettings.GameSettings is the real grade struct rather than the empty dummy.

// Define the game custom cbuffer structs.
#include "GameCBuffers.hlsl"
// The shared Common, which pulls "Settings.hlsl" and its LumaSettings cbuffer with our GameSettings
#include "../../Includes/Common.hlsl"
