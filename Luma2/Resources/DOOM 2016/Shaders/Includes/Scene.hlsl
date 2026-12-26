#ifndef DOOM_2016_SCENE_HLSL
#define DOOM_2016_SCENE_HLSL

// For Luma's 16 bit images of the scene, linear with highlights far above 1. The game's R11G11B10_FLOAT clamps what is negative, which
// upscalers ring to and sharpening adds to. A NaN, 0 here, would never leave the history, nor would an infinity leave a blur.
float4 SanitizeScene(float3 color)
{
   return float4(color >= 0.0 ? min(color, 64512.0) : 0.0, 1.0); // The game's format's largest blue
}

#endif // DOOM_2016_SCENE_HLSL
