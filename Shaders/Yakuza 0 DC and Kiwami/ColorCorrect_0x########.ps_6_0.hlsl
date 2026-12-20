// Yakuza Kiwami ps_ccr_* and fx_ccr_*_mask*: every permutation of the color correct but the one without any grade (0x99116E8E, its own file).
// The grade is the vanilla one, from the decompiled DXIL; see "ColorCorrect.hlsl" for what runs around it.

#include "Includes/ColorCorrect.hlsl"

// Each permutation list holds the Yakuza Kiwami hashes, then their Yakuza 0 Director's Cut twins (the same code).
#if _064069A9 || _19119791 || _20579838 || _205D75F8 || _56F12D55 || _5D77D604 || _5EF619B4 || _6A3DAC9E || \
    _6BCBF281 || _6D1C9FA9 || _A78E78A7 || _B82F56C5 || _C198424E || _C29C4AB0 || _CD437C1A || _D7FA738E || \
    _EEDDE2B4 || _F0C9699F || _2EC53A03 || _D2421305 || _2F965246 || _F2F09A4E || _088E8283 || _2E5B0380 || \
    _3680579F || _6AA3023E || _8219A12C || _374AD627 || _2D43043E || _D11A0E54 || _7E6401DB || _9B262F30 || \
    _97DD473F || _3A09E0B6 || _9F71E68D || _B34FBFA4
#define CCR_HLS 1 // hls: hue, lightness and saturation through the hue texture (s1)
#else
#define CCR_HLS 0
#endif
#if _064069A9 || _20579838 || _205D75F8 || _58514F0F || _58953ECA || _58F2C4F0 || _5EF619B4 || _5FAFE955 || \
    _6AB907C7 || _6BCBF281 || _6D1C9FA9 || _89305791 || _996843BB || _9DAF7DB7 || _B0EFB0C5 || _B2A5A291 || \
    _BF672B8C || _C198424E || _C29C4AB0 || _CD437C1A || _EEDDE2B4 || _2EC53A03 || _2F965246 || _F2F09A4E || \
    _92860786 || _76F0AF91 || _6BB3F5CA || _3680579F || _25E478F2 || _B7219688 || _8219A12C || _374AD627 || \
    _1EBB2351 || _71F2C053 || _821B1EEF || _6A522411 || _F959448C || _DA24F077 || _7E6401DB || _9B262F30 || \
    _97DD473F || _9F71E68D
#define CCR_SATURATION_CONTRAST 1 // sc: saturation and contrast (the saturation in HLS with CCR_HLS, in Y'CbCr without it)
#else
#define CCR_SATURATION_CONTRAST 0
#endif
#if _06317C91 || _17B5EBE2 || _5ED223C8 || _610F5616 || _61966971 || _9ECD97D6 || _B3FB5120 || _B65DCB82 || \
    _531AE3C2 || _C41167E8 || _55725573 || _0B1FDA5E || _4D451698 || _FD0CFC1A || _EA825DED || _E21FFB4D
#define CCR_CONTRAST 1 // c: contrast alone
#else
#define CCR_CONTRAST 0
#endif
#if _06317C91 || _064069A9 || _17B5EBE2 || _205D75F8 || _40982C7F || _4E638B19 || _58953ECA || _58F2C4F0 || \
    _5D77D604 || _610F5616 || _6AB907C7 || _6D1C9FA9 || _996843BB || _9DAF7DB7 || _A78E78A7 || _B0EFB0C5 || \
    _B2A5A291 || _B65DCB82 || _C198424E || _CB74D2A0 || _CD437C1A || _D7FA738E || _EE029834 || _EEDDE2B4 || \
    _F0C9699F || _531AE3C2 || _2EC53A03 || _C41167E8 || _F2F09A4E || _78CC3CC7 || _730E5427 || _76F0AF91 || \
    _6BB3F5CA || _2E5B0380 || _0B1FDA5E || _B7219688 || _374AD627 || _71F2C053 || _821B1EEF || _2D43043E || \
    _6A522411 || _F959448C || _E21FFB4D || _7E6401DB || _D9569579 || _97DD473F || _3A09E0B6 || _082680F6 || \
    _9F71E68D || _B34FBFA4
#define CCR_GAMMA 1 // gm
#else
#define CCR_GAMMA 0
#endif
#if _06317C91 || _064069A9 || _1CA987C6 || _20579838 || _205D75F8 || _40982C7F || _56F12D55 || _58953ECA || \
    _58F2C4F0 || _5FAFE955 || _61966971 || _6AB907C7 || _6D1C9FA9 || _996843BB || _9DAF7DB7 || _A78E78A7 || \
    _B3FB5120 || _B65DCB82 || _B82F56C5 || _BF672B8C || _C29C4AB0 || _CB74D2A0 || _EEDDE2B4 || _F0C9699F || \
    _FC89801D || _531AE3C2 || _2EC53A03 || _666F4F66 || _2F965246 || _F2F09A4E || _78CC3CC7 || _088E8283 || \
    _76F0AF91 || _6BB3F5CA || _25E478F2 || _4D451698 || _B7219688 || _374AD627 || _71F2C053 || _821B1EEF || \
    _2D43043E || _EA825DED || _E21FFB4D || _D11A0E54 || _DA24F077 || _9B262F30 || _D9569579 || _9F71E68D || \
    _B34FBFA4 || _F7084089
#define CCR_GAIN 1 // gi
#else
#define CCR_GAIN 0
#endif
#if _064069A9 || _19119791 || _4E638B19 || _56F12D55 || _58514F0F || _58F2C4F0 || _5ED223C8 || _5EF619B4 || \
    _5FAFE955 || _610F5616 || _6AB907C7 || _6D1C9FA9 || _996843BB || _9DAF7DB7 || _B0EFB0C5 || _B3FB5120 || \
    _B65DCB82 || _B6C95B59 || _C198424E || _C29C4AB0 || _CB74D2A0 || _D7FA738E || _EEDDE2B4 || _F0C9699F || \
    _FC89801D || _2EC53A03 || _D2421305 || _730E5427 || _088E8283 || _92860786 || _6BB3F5CA || _55725573 || \
    _3680579F || _25E478F2 || _0B1FDA5E || _B7219688 || _374AD627 || _71F2C053 || _821B1EEF || _6A522411 || \
    _EA825DED || _E21FFB4D || _AC65E7BC || _7E6401DB || _9B262F30 || _D9569579 || _3A09E0B6 || _9F71E68D || \
    _B34FBFA4 || _F7084089
#define CCR_OFFSET 1 // of
#else
#define CCR_OFFSET 0
#endif
#if _6AB907C7 || _EEDDE2B4 || _B7219688 || _9F71E68D
#define CCR_CHROMATIC_ABERRATION 1 // ca: one tap per channel
#else
#define CCR_CHROMATIC_ABERRATION 0
#endif
#if _58F2C4F0 || _6D1C9FA9 || _9DAF7DB7 || _6BB3F5CA || _374AD627 || _821B1EEF
#define CCR_MASK 1 // mask: a second color correct over a copy of the first one's output, blended by a mask (s2)
#else
#define CCR_MASK 0
#endif
#if _9DAF7DB7 || _821B1EEF
#define CCR_NO_TONE_RANGES 1 // n: no shadow / midtone / highlight adjustments
#else
#define CCR_NO_TONE_RANGES 0
#endif
Texture2D<float4> s0_t : register(t0);
SamplerState s0_s : register(s0);
#if CCR_HLS
Texture2D<float4> s1_t : register(t1); // The color of a hue (x) and saturation (y) at lightness 0.5
SamplerState s1_s : register(s1);
#endif
#if CCR_MASK
Texture2D<float4> s2_t : register(t2);
SamplerState s2_s : register(s2);
#endif

// [0] hue, lightness, saturation, contrast
// [1] gamma, mask opacity
// [2] gain, [3] offset
// [2].w, [3].w, [4].w: chromatic aberration of red, green, blue
// Adjustments per tone range (shadows, midtones, highlights): [4] saturation, [8] contrast, [5] [9] [13] gamma of red, green, blue;
// per channel: [6] [10] [14] gain of the shadows, midtones, highlights, [7] [11] [15] their offset
cbuffer cb_user : register(b9)
{
   float4 c_ps_user[16] : packoffset(c000.x);
};

float3 SampleScene(float2 uv)
{
#if CCR_CHROMATIC_ABERRATION
   const float3 inset = float3(c_ps_user[2].w, c_ps_user[3].w, c_ps_user[4].w);
   const float3 scale = 1.0 - inset - inset;
   const float red = YKR_ColorCorrectScene(s0_t.Sample(s0_s, scale.r * uv + inset.r)).r;
   const float green = YKR_ColorCorrectScene(s0_t.Sample(s0_s, scale.g * uv + inset.g)).g;
   const float blue = YKR_ColorCorrectScene(s0_t.Sample(s0_s, scale.b * uv + inset.b)).b;
   return float3(red, green, blue);
#elif CCR_MASK
   return YKR_ColorCorrectCanvas(s0_t.Sample(s0_s, uv)).rgb;
#else
   return YKR_ColorCorrectScene(s0_t.Sample(s0_s, uv)).rgb;
#endif
}

// "uv.zw" is the mask's
float3 Grade(float4 uv)
{
   const float3 scene = SampleScene(uv.xy);
   float3 color = scene;

#if CCR_NO_TONE_RANGES
   const float3 tone_ranges = 0.0;
#else
   const float average = dot(scene, 1.0 / 3.0);
   const float shadows = (1.0 - average) * (1.0 - average);
   const float highlights = average * average;
   const float3 tone_ranges = saturate(float3(shadows, 1.0 - highlights - shadows, highlights));
#endif

#if CCR_HLS
   const float max_channel = max3(color);
   const float min_channel = min3(color);
   const float range = max_channel - min_channel;
   const float sum = max_channel + min_channel;
   const float lightness = sum * 0.5 + c_ps_user[0].y;
   float saturation = range / (lightness < 0.5 ? sum : 2.0 - sum);
#if CCR_SATURATION_CONTRAST
   saturation = (c_ps_user[0].z + dot(c_ps_user[4].xyz, tone_ranges)) * saturation + saturation;
#endif
   // A grey divides by 0 here, as in vanilla
   const float3 sectors = c_ps_user[0].x + float3(0.0, 2.0, 4.0) + (color.gbr - color.brg) / range;
   const float3 is_sector = float3(color.r == max_channel, color.g == max_channel && color.g != color.r, color.b == max_channel && color.b != color.r && color.b != color.g);
   color = s1_t.Sample(s1_s, float2(dot(sectors, is_sector) / 6.0, saturate(saturation))).rgb;
   const float target_lightness = saturate(lightness);
   if (target_lightness <= 0.5)
   {
      color -= color * ((0.5 - target_lightness) * 2.0);
   }
   else
   {
      color += (1.0 - color) * ((target_lightness - 0.5) * 2.0);
   }
#elif CCR_SATURATION_CONTRAST
   // Full range BT.601 Y'CbCr
   const float luma = dot(float3(0.299, 0.587, 0.114), color) + c_ps_user[0].y;
   const float2 cbcr = (dot(c_ps_user[4].xyz, tone_ranges) + 1.0 + c_ps_user[0].z) * float2(dot(float3(-0.16874, -0.33126, 0.5), color), dot(float3(0.5, -0.41869, -0.08131), color));
   const float3 ycbcr = float3(luma, cbcr);
   color = float3(dot(float3(1.0, 0.0, 1.402), ycbcr), dot(float3(1.0, -0.34414, -0.71414), ycbcr), dot(float3(1.0, 1.772, 0.0), ycbcr));
#endif

#if CCR_SATURATION_CONTRAST || CCR_CONTRAST
   float contrast = c_ps_user[0].w;
#if CCR_SATURATION_CONTRAST
   contrast += dot(c_ps_user[8].xyz, tone_ranges);
#endif
   color = saturate(color / (1.0 - contrast * 2.0) - contrast);
#endif

#if CCR_GAMMA
   const float3 gamma = c_ps_user[1].rgb + float3(dot(c_ps_user[5].xyz, tone_ranges), dot(c_ps_user[9].xyz, tone_ranges), dot(c_ps_user[13].xyz, tone_ranges));
   color = saturate(pow(color, gamma / 2.2));
#endif

#if CCR_GAIN
   color *= c_ps_user[2].rgb;
   color *= 1.0 - c_ps_user[6].rgb * tone_ranges.x;
   color *= 1.0 - c_ps_user[10].rgb * tone_ranges.y;
   color *= 1.0 - c_ps_user[14].rgb * tone_ranges.z;
   color = saturate(color);
#endif

#if CCR_OFFSET
   color += c_ps_user[7].rgb * tone_ranges.x + c_ps_user[11].rgb * tone_ranges.y + c_ps_user[15].rgb * tone_ranges.z + c_ps_user[3].rgb;
#endif
   color = lerp(scene, saturate(color), LumaSettings.GameSettings.ColorGradingIntensity);

#if CCR_MASK
   color = lerp(scene, color, c_ps_user[1].w * s2_t.Sample(s2_s, uv.zw).x);
#endif
   return color;
}

#if CCR_MASK
float4 main(
    linear float4 COLOR : COLOR,
    linear float4 TEXCOORD : TEXCOORD) : SV_Target
{
   return YKR_ColorCorrectCanvasOutput(float4(Grade(TEXCOORD), COLOR.a));
}
#else
// The grade of the vanilla and of the HDR scene (see "ColorCorrect.hlsl")
float4 main(
    linear float2 TEXCOORD : TEXCOORD) : SV_Target
{
   const float4 vanilla_graded = float4(Grade(TEXCOORD.xyxy), 1.0);
   float4 hdr_graded = vanilla_graded;
   [branch] if (YKR_ColorCorrectHDR())
   {
      ykr_color_correct_compressed = true;
      hdr_graded.rgb = Grade(TEXCOORD.xyxy);
   }
   return YKR_ColorCorrectOutput(vanilla_graded, hdr_graded);
}
#endif
