// Mass Effect 2 (2010) game-local Common. Include this instead of "../Includes/Common.hlsl": it defines
// "LUMA_GAME_CB_STRUCTS" (in "GameCBuffers.hlsl") before "Settings.hlsl", so "GameSettings" is the real game struct.

// The game's cbuffer structs first (see above).
#include "GameCBuffers.hlsl"
// Then the shared Common, which pulls "Settings.hlsl" and the LumaSettings cbuffer with our GameSettings.
#include "../../Includes/Common.hlsl"
