// Mass Effect 2 (2010) constant-colour fill (UE3 FOneColorPixelShader): screen fades, letterbox bars, menu
// backdrops. Vanilla writes it unclamped, and the saturate restores the 8-bit canvas clamp, as ME1 2007 does by
// patching its fill shaders' bytecode. No texture, so no dgVoodoo mask.
#include "Includes/CanvasUI.hlsl"

// The colour is the constant PsConstants[8]. The alpha comes from the constant too (0xDE418D30, 2.81.3 0x7B090F39),
// or from TEXCOORD5.w (v10.w) in the faded variant (0xD8C503D9, 0x7504EFB1).
void main(DGV_MAIN_SIGNATURE)
{
#if _D8C503D9 || _7504EFB1
   const float alpha = v10.w; // `mov o0.xyz, cb4[8]` + `mov o0.w, v10.wwww` in the original
#else
   const float alpha = CanvasMul.w; // `mov o0.xyzw, cb4[8].xyzw` in the original
#endif
   o0 = saturate(float4(CanvasMul.rgb, alpha));
}
