#ifndef SRC_GAME_SETTINGS_HLSL
#define SRC_GAME_SETTINGS_HLSL

// Include this after the global "Settings.hlsl" file.

// 1 = the grade continued past its table in Gather_0x######## (from the tangent in HDR, from the table's end in SDR), then the
// C-infinity display map (HDR) or the rolloff to 1 (SDR),
// 0 = vanilla clamped SDR in every display mode
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

#endif // SRC_GAME_SETTINGS_HLSL
