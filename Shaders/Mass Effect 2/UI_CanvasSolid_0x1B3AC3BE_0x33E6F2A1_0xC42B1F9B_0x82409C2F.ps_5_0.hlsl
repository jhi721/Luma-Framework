// Mass Effect 2 (2010) UE3 Canvas solid-colour quad: no texture, colour straight from the vertex colour. Menu
// backdrops and full-screen fades. See "Includes/CanvasUI.hlsl": vanilla body plus the 8-bit clamp.
#include "Includes/CanvasUI.hlsl"

// This shader reads COLOR0 (v2), and in the fade variant (0x33E6F2A1, 2.81.3 0x82409C2F) also COLOR1.w (v3.w), which
// scales alpha.
void main(DGV_MAIN_SIGNATURE)
{
   float4 c = ME2_CanvasTransform(v2);
#if _33E6F2A1 || _82409C2F
   c.w *= v3.w; // `mul o0.w, r0.wwww, v3.wwww` in the original
#endif
   o0 = saturate(c);
}
