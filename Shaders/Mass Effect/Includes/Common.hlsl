// Mass Effect (2007) game-local Common. Include this instead of "../Includes/Common.hlsl": it defines
// "LUMA_GAME_CB_STRUCTS" (in "GameCBuffers.hlsl") before "Settings.hlsl", so "GameSettings" is the real grade struct.

// clang-format off
// Keep this order (see above).
#include "GameCBuffers.hlsl"
#include "../../Includes/Common.hlsl"
// clang-format on
