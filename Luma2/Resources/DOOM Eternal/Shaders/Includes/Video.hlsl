#ifndef DOOM_ETERNAL_VIDEO_HLSL
#define DOOM_ETERNAL_VIDEO_HLSL

// The game's Bink videos: planes of Y'CbCr to R'G'B'. The game decodes every video as BT.601 in limited range, which only its Bink 1 file is
// (UAC_LoadingScreen.bik). The Bink 2 ones are in full range, by the matrix that Bink gives with each file: vanilla clips their shadows below 16
// and their highlights above 235. Main.cpp tells the limited ones apart, which get the game's decoding. All but the decoding is the game's.

cbuffer viewUniforms : register(b0, space0)
{
   float4 ProjectionMatrixZ;
   float4 ProjectionMatrixY;
   float4 RenderViewSize;
   float4 CenteredViewProjectionMatrixX;
   float4 CenteredViewProjectionMatrixY;
   float4 CenteredViewProjectionMatrixZ;
   float4 CenteredViewProjectionMatrixW;
   float4 CustomCenteredViewProjectionMatrixX;
   float4 CustomCenteredViewProjectionMatrixY;
   float4 CustomCenteredViewProjectionMatrixZ;
   float4 CustomCenteredViewProjectionMatrixW;
   float4 CustomCenteredViewProjectionMatrixX2;
   float4 CustomCenteredViewProjectionMatrixY2;
   float4 CustomCenteredViewProjectionMatrixZ2;
   float4 CustomCenteredViewProjectionMatrixW2;
   float CustomViewProjectionDepthRangeNDC;
   float CustomViewProjectionDepthBias;
   float FrustumVecTL_X;
   float FrustumVecTL_Y;
   float FrustumVecTL_Z;
   float FrustumVecDirX_X;
   float FrustumVecDirX_Y;
   float FrustumVecDirX_Z;
   float FrustumVecDirY_X;
   float FrustumVecDirY_Y;
   float FrustumVecDirY_Z;
   float GlobalViewOrigin_X;
   float GlobalViewOrigin_Y;
   float GlobalViewOrigin_Z;
   float GlobalViewOriginDeltaToPrev_X;
   float GlobalViewOriginDeltaToPrev_Y;
   float GlobalViewOriginDeltaToPrev_Z;
   float LightGridBounds;
   uint LightGridCascades;
   float LightGridResolution_X;
   float LightGridResolution_Y;
   float LightGridResolution_Z;
   float ViewOriginOffset_X;
   float ViewOriginOffset_Y;
   float ViewOriginOffset_Z;
   float ConstantOne;
   float LocalViewOrigin_X;
   float LocalViewOrigin_Y;
   float LocalViewOrigin_Z;
   float ViewAspectRatio;
   float UIMult;
}

cbuffer surfaceUniforms : register(b0, space2)
{
   float4 VertexMaterialUVBoundsMinScale;
   float VertexPositionBoundsScale_X;
   float VertexPositionBoundsScale_Y;
   float VertexPositionBoundsScale_Z;
   float VertexPositionBoundsMin_X;
   float VertexPositionBoundsMin_Y;
   float VertexPositionBoundsMin_Z;
   float BinkFullscreenMode; // From 2 on, what's around the picture is black. With 3 it's transparent too.
   float BinkAspectRatio;
   float BinkHasAlpha; // The game's: 0 or 1. Luma's for a video in limited range (Main.cpp): -1, or -2 with alpha.
}

SamplerState LinearClampSampler : register(s3, space0);

Texture2D<float> LumaPlane : register(t1, space2); // Y'
Texture2D<float> CrPlane : register(t2, space2);
Texture2D<float> CbPlane : register(t3, space2);
Texture2D<float> AlphaPlane : register(t4, space2);

float3 DecodeVideo(float2 uv)
{
   const float3 planes = float3(LumaPlane.SampleLevel(LinearClampSampler, uv, 0.0), CrPlane.SampleLevel(LinearClampSampler, uv, 0.0), CbPlane.SampleLevel(LinearClampSampler, uv, 0.0));
   if (BinkHasAlpha < 0.0)
   {
      // The game's numbers
      return planes.x * 1.16412353515625 + float3(1.595794677734375, -0.8134765625, 0.0) * planes.y + float3(0.0, -0.391448974609375, 2.017822265625) * planes.z + float3(-0.870655059814453125, 0.529705047607421875, -1.081668853759765625);
   }
   const float luma = planes.x;
   const float cr = planes.y - 128.0 / 255.0;
   const float cb = planes.z - 128.0 / 255.0;
   return saturate(float3(luma + 1.402 * cr, luma - 0.344136 * cb - 0.714136 * cr, luma + 1.772 * cb));
}

// Not multiplied by the alpha, which isn't clipped
float4 ShadeVideo(float4 tint, float2 uv)
{
   const float outside = all(uv >= 0.0 && uv <= 1.0) ? 0.0 : 1.0;
   float3 color = DecodeVideo(uv);
   color *= 1.0 - (BinkFullscreenMode >= 2.0 ? outside : 0.0);
   float alpha = 1.0;
   [branch] if (BinkHasAlpha > 0.0 || BinkHasAlpha == -2.0)
   {
      alpha = AlphaPlane.Sample(LinearClampSampler, uv);
   }
   alpha *= 1.0 - (BinkFullscreenMode == 3.0 ? outside : 0.0);
   return float4(color * tint.rgb * UIMult, alpha * tint.a);
}

#endif // DOOM_ETERNAL_VIDEO_HLSL
