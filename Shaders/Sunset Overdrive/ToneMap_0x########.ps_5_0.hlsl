// The 16 "PS_ToneMap*" permutations ("shader_hashes_ToneMap", redirected here in main.cpp's "DllMain"); only the vignette needs a define
#if _58E6385C || _633A5894 || _D6B7231C || _E3E7DD84 || _980ACE18 || _2F20FD47 || _902D30F9 || _B2BBC089
#define TONEMAP_VIGNETTE 1
#else
#define TONEMAP_VIGNETTE 0
#endif
#include "Includes/ToneMap.hlsl"
