#ifndef SRC_GAME_SETTINGS_HLSL
#define SRC_GAME_SETTINGS_HLSL

// Include this after the global "Settings.hlsl" file

/////////////////////////////////////////
// Resident Evil HD Remasters LUMA advanced settings
/////////////////////////////////////////

// 1 = Luma (the frame kept above 1 through the clips and the color correct, HDR display map, SDR rolloff), 0 = vanilla clipped frame
// on every display
#ifndef TONEMAP_TYPE
#define TONEMAP_TYPE 1
#endif

#endif // SRC_GAME_SETTINGS_HLSL
