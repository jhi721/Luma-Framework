#ifndef BORDERLANDS_2_SCENE_DEPTH_HLSL
#define BORDERLANDS_2_SCENE_DEPTH_HLSL

// The view depth in the scene's alpha: -(depth / 32)^2 up to 4096 units, (depth / 8192)^2 past it
float DecodeSceneDepth(float encoded)
{
   return sqrt(abs(encoded)) * (encoded > 0.0 ? 8192.0 : 32.0);
}

#endif // BORDERLANDS_2_SCENE_DEPTH_HLSL
