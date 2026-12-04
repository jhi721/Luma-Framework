// XeGTAO (https://github.com/GameTechDev/XeGTAO) and GT-VBAO in place of KEX's Intel ASSAO.
// main.cpp "RunXeGTAO" dispatches the passes at the chain's first draw (PrepareDepths 0x7261A809, the standard depth permutation) and
// skips the rest of it; "apply_ps" takes the place of the Apply's pixel shader (0x9D448C4F), whose multiply blend darkens the scene by
// the visibility.
// - Every pass runs over the whole depth texture at full resolution (no deinterleaving).
// - Depth = PrepareDepths' t0 (full resolution D24, standard 0 near / 1 far), unpacked as ASSAO does with the game's AO constants.
// - Normals = the scene's RT1 (R8G8B8A8_SNORM view space, raw: ASSAO's Generate dots them with the positions as they are).
// - Noise: frame % 64 with an upscaler (it accumulates the lit scene the AO multiplies into, so one denoise pass), 0 otherwise.

#include "Includes/GameCBuffers.hlsl"

// The game's ASSAOConstants (304 bytes): the PrepareDepths draw's PS cb0, rebound at CS b0
cbuffer AOConstants : register(b0)
{
   float4 ao_consts[19]; // [1].xy DepthUnpackConsts, [2].xy NDCToViewMul, [2].zw NDCToViewAdd, [5].x EffectRadius, [7].x DepthPrecisionOffsetMod
}

// The game's r_ao_depthPrecisionOffset (0.995): the D24 depth self occludes grazing planes with Intel's FP32 value
#define XE_GTAO_DEPTH_PRECISION_OFFSET ao_consts[7].x

cbuffer LumaXeGTAO : register(b1)
{
   CB::XeGTAOConstants gtao_constants;
}

#define FinalValuePowerRT          gtao_constants.final_value_power
#define RadiusOverrideRT           gtao_constants.radius_override
#define DebugViewRT                gtao_constants.debug_view
#define NoiseIndexRT               gtao_constants.noise_index
#define THIN_OCCLUDER_COMPENSATION gtao_constants.thin_occluder_compensation

// The game's r_ao_effectRadius, in view depth units. RadiusOverrideRT > 0 wins.
#define EFFECT_RADIUS                  ao_consts[5].x

#define XE_GTAO_PIXEL_SIZE_FROM_SOURCE 1 // tex0 is sized like the output in every pass

// ASSAO's convention is XeGTAO's (Intel derived one from the other): view.xy = (uv * mul + add) * viewZ, uv over the whole texture
#define NDC_TO_VIEW_MUL ao_consts[2].xy
#define NDC_TO_VIEW_ADD ao_consts[2].zw

#define NORMAL_Z_SIGN   1.0 // The raw normal; -1 flips z if the Normals debug view proves the convention inverted

// R8_UNORM visibility (1 = open), multiplied into the scene by the Apply's blend
#define XE_GTAO_FINAL_OUTPUT_TYPE unorm float
#define XE_GTAO_ENCODE_FINAL(v)   (v)

// ASSAO's "ScreenSpaceToViewSpaceDepth" (PrepareDepths' standard depth permutation)
float XeGTAO_ScreenSpaceToViewSpaceDepth(const float screenDepth)
{
   return ao_consts[1].x / (ao_consts[1].y - screenDepth);
}

Texture2D<float4> normals : register(t1);

float3 XeGTAO_LoadViewspaceNormal(uint2 pixCoord)
{
   // Texels no scene draw wrote (sky, cleared RT1) hold 0, which "normalize" turns into NaN: they face the camera instead
   const float3 raw = normals.Load(int3(pixCoord, 0)).xyz;
   const float3 n = (dot(raw, raw) > 1e-6 ? normalize(raw) : float3(0.0, 0.0, -1.0));
   return float3(n.xy, n.z * NORMAL_Z_SIGN);
}

#if XE_GTAO_APPLY_PS
// The Apply's replacement (main.cpp "XEGTAO_APPLY_PS"), with its vertex shader (0x1B63C110: SV_Position, TEXCOORD0): the visibility at
// the pixel. The game's QuarterResPixelSize origin is 0 at full screen, and the visibility covers the whole texture. Without the passes'
// include: it declares groupshared memory, which pixel shaders refuse.
Texture2D<float> visibility : register(t0);

float4 apply_ps(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target
{
   const float v = visibility.Load(int3(pos.xy, 0));
   return float4(v, v, v, 1.0);
}
#else
// GT-VBAO ("gtvbao_main_pass_cs", main.cpp "g_gtvbao_enable"): Saints Row IV's settings; its power (main.cpp) matches ASSAO High
#ifndef GTVBAO_SLICE_COUNT
#define GTVBAO_SLICE_COUNT 2.0
#endif
#ifndef GTVBAO_STEP_COUNT
#define GTVBAO_STEP_COUNT 8.0
#endif
#ifndef GTVBAO_THICKNESS
#define GTVBAO_THICKNESS(effectRadius) (0.2 * (effectRadius))
#endif
#include "../Includes/GTVBAO.hlsl"
#endif
