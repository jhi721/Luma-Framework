#ifndef SRC_GAME_SETTINGS_HLSL
#define SRC_GAME_SETTINGS_HLSL

// Include this after the global "Settings.hlsl" file

// 0 = vanilla SDR (clipped like the 8 bit targets), 1 = Luma HDR (the extended vanilla grade, display mapped at the final copy).
// Mirrored in c++ ("shader_defines_data"), which overrides it.
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

#endif // SRC_GAME_SETTINGS_HLSL
