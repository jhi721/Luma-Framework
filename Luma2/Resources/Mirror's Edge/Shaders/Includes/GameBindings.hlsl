#ifndef LUMA_MIRRORS_EDGE_GAME_BINDINGS
#define LUMA_MIRRORS_EDGE_GAME_BINDINGS

#include "Includes/Compat/DgVoodoo.hlsl"

// The cbuffers every replaced dgVoodoo pass shares (tonemap, GammaCorrection, DoF/bloom gather, Bink video). Textures, samplers and
// the b4 row aliases differ per pass, so each file declares its own.

// b3 is dgVoodoo's state and b4 the D3D9 pixel constants (c0 at row 8), both at the original shaders' sizes.
cbuffer DgVoodooState : register(b3)
{
   float4 DgvConstants[77] : packoffset(c0);
}

cbuffer PixelShaderConstants : register(b4)
{
   float4 PsConstants[236] : packoffset(c0);
}

#endif // LUMA_MIRRORS_EDGE_GAME_BINDINGS
