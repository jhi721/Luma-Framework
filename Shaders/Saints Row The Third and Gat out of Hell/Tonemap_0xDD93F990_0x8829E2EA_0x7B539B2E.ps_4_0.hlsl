// The final composites, one per hash (Core defines "_<HASH>" for the one being built):
// rl_hdr_13 (0xDD93F990): bloom, the 1.49 shoulder and the color LUT (PostProcess 1/2).
// rl_hdr_09 (0x8829E2EA): rl_hdr_13 without the color LUT.
// rl_hdr_08 (0x7B539B2E): the final composite with post processing off (PostProcess 0).
#include "Luma_SR3_Tonemap.hlsl"

void main(float4 pos : SV_Position, float2 uv : TEXCOORD0, out float4 o0 : SV_Target0)
{
#if _7B539B2E
   o0 = SR3_TonemapNoPost(uv);
#elif _8829E2EA
   o0 = SR3_TonemapNoLUT(uv);
#else // _DD93F990
   o0 = SR3_TonemapLUT(uv);
#endif
}
