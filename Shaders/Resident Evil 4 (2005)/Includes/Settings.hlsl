#ifndef SRC_GAME_SETTINGS_HLSL
#define SRC_GAME_SETTINGS_HLSL

// Include this after the global "Settings.hlsl" file

// 1 = Luma (the frame kept above 1 through the bloom add, frame blend and color filter, HDR display map, SDR rolloff), 0 = vanilla
// clipped frame on every display
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

#endif // SRC_GAME_SETTINGS_HLSL
