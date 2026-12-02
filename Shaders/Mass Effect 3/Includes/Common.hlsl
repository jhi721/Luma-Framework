// Mass Effect 3 (2012) - game-local Common. Include this instead of "../Includes/Common.hlsl": it defines
// "LUMA_GAME_CB_STRUCTS" (through "GameCBuffers.hlsl") before "Settings.hlsl", so "GameSettings" is the real struct.

// clang-format off
// Don't sort.
#include "GameCBuffers.hlsl"
#include "../../Includes/Common.hlsl"
// clang-format on
