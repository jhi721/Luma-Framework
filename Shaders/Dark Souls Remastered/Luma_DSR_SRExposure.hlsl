// FSR's exposure (FSR-Best-Practices FIN-4): the multiplier the tonemap applies to the scene the upscaler reads, written into the 1x1
// texture FSR takes. Runs at the tonemap (main.cpp "WriteSRExposure") with its $Globals (PS cb0) at CS b0 and its adapted luminance
// at t0; the upscaler runs before the tonemap, so it reads the frame before's.

#include "Includes/Common.hlsl"
#include "Includes/Tonemap.hlsl" // The tonemap's $Globals, ExposureScale

// The tonemap variant's exposure: 0 the adapted luminance (Fil_HDR_PBL_ColAdj), 1 the fixed one (Fil_HDR_PBL), 2 the scene scale
// (Fil_HDR_ColAdj, Fil_HDR), 3 none (Fil_HDR_Menu)
#define ExposureModeRT LumaData.CustomData1

Texture2D<float4> adapted_luminance : register(t0); // 1x1
RWTexture2D<float> exposure : register(u0);

[numthreads(1, 1, 1)] void main() {
   float value = LumaSettings.GameSettings.Exposure;
   if (ExposureModeRT == 0)
   {
      value = ExposureScale(clamp(adapted_luminance.Load(int3(0, 0, 0)).x, DL_FREG_056.z, DL_FREG_056.w));
   }
   else if (ExposureModeRT == 1)
   {
      value = ExposureScale(DL_FREG_056.z);
   }
   else if (ExposureModeRT == 2)
   {
      value *= DL_FREG_056.z;
   }
   // FSR divides by it: 0 (the Exposure slider at 0), NaN or Inf would turn its output to NaN
   exposure[uint2(0, 0)] = IsFinitePositive(value) ? value : 1.0;
}
