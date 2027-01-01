#pragma once

#include <cstdint>
#include <span>
#include <utility>

// The game's shaders. Yakuza 0 Director's Cut has the DXIL of Yakuza Kiwami's under other container hashes, so each list holds both
// games': the Kiwami hash, then the Yakuza 0 one where it differs.
namespace Hashes {
// They read the fp16 scene into a target that is not upgraded: ps_down_sample_2x4 (the glow source) and ps_glow_pass0 (its threshold) an
// 8 bit one, ps_down_sample_4x4_with_glare (the auto exposure meter) an R32 one. Their replacements then clamp the scene as vanilla did.
// Not ps_down_sample_4x4 0x53B63FF4: it reads the 8 bit glow copy.
inline constexpr uint32_t VANILLA_SCENE_SOURCES[] = {0xEDB2FBDE, 0x5A5BE41A, 0x88B980FC, 0x2AAE2239, 0x68A0C136, 0x78571879};
// ps_normal, ps_normal_pt, ps_normal_tree(_pt) and the characters' ps_normal_mask_n(_pt, _wk): their targets are the view normals and the
// scene depth
inline constexpr uint32_t DEPTH_PREPASS[] = {0x3042199D, 0x290B6E5D, 0x4FA302B9, 0xAD541A31, 0x4F16A152, 0xB61B8C83, 0xD9458156, 0x9F23D6A5, 0x8146B106, 0xFAE558D6, 0xB805419B, 0x36BFA986, 0x898DF083, 0xEE07C817};
// ps_resolve_alphaluma: its target is the canvas FXAA reads
inline constexpr uint32_t FXAA_INPUT[] = {0xBF71EF76, 0x44600EFD};
// fx_ssao_test and fx_ssao: their t0 is the scene depth, complete there and in a state pixel shaders read
inline constexpr uint32_t SSAO[] = {0x5F373FFF, 0xCDC0E29D, 0x83F4F60B, 0x78F5B268};
// The low resolution depth draw (t0 = the full D32S8). It comes after the hair prepass, which writes depth after the SSAO draw.
inline constexpr uint32_t DEPTH_COPY[] = {0x053562E5};
// fx_fxaa311 at its 4 qualities. The "linear" permutations read a linear canvas: they stay.
inline constexpr uint32_t FXAA[] = {0x47272CCB, 0x752C4AA5, 0xF1B4271C, 0xAE593712, 0xE4123563, 0x3DA841CC, 0x03933167, 0x2A2155F8};
// XeGTAO runs at fx_ssao_test, in place of the whole SSAO chain
inline constexpr uint32_t SSAO_TEST[] = {0x5F373FFF, 0xCDC0E29D};
// fx_ssao_temporal_filter and ps_ssao_blur
inline constexpr uint32_t SSAO_FILTERS[] = {0xC806318D, 0xE0D04C3C, 0x2AA0CC2B, 0x752FDD43};
// Writes the AO into the alpha of the screen shadow mask, which the materials read
inline constexpr uint32_t SSAO_UPSAMPLING[] = {0x18B4D161, 0x1D856D98};
// The glow: pass 0 writes its level 0, the 8 pass 1 draws blur it down to 4 levels, pass 2 sums them with level 0
inline constexpr uint32_t GLOW_PASS0[] = {0x88B980FC, 0x2AAE2239};
inline constexpr uint32_t GLOW_PASS1[] = {0x4050FD15, 0x5E75F1D1};
// The chromatic aberration variant, not replaced
inline constexpr uint32_t GLOW_PASS1_CHROMATIC[] = {0x8B729110, 0xB4190489};
inline constexpr uint32_t GLOW_PASS2[] = {0x1EE5A3E2, 0xB8BB6184};
// In place of pass 2 in some stages, same target. Not replaced.
inline constexpr uint32_t GLOW_PASS2_5[] = {0x928D48D6, 0xF1545D7A};
// ps_flickerfree_fast, a plain copy the game draws in many places: the glow composite is the one that blends ONE/ONE. The exposure meter and
// the water read the glow target before it, so Bloom Intensity is applied at the composite and not in the target.
inline constexpr uint32_t GLOW_COMPOSITE[] = {0xBA1E66BE, 0xD30DE54B};
// Every ps_ccr_* and the 3 fx_ccr_*_mask (a second ccr over a copy of the first one's output). The scene it reads is the target of the draw
// right before it on its list.
inline constexpr uint32_t COLOR_CORRECT[] = {0x6D1C9FA9, 0x374AD627, 0x58F2C4F0, 0x6BB3F5CA, 0x9DAF7DB7, 0x821B1EEF, 0x9ECD97D6, 0xFD0CFC1A, 0x61966971, 0x4D451698, 0xB3FB5120, 0xEA825DED, 0x17B5EBE2, 0xC41167E8, 0x06317C91, 0x531AE3C2, 0xB65DCB82, 0xE21FFB4D, 0x610F5616, 0x0B1FDA5E, 0x5ED223C8, 0x55725573, 0x1CA987C6, 0x666F4F66, 0xFC89801D, 0xF7084089, 0xEE029834, 0x082680F6, 0x40982C7F, 0x78CC3CC7, 0xCB74D2A0, 0xD9569579, 0x4E638B19, 0x730E5427, 0x6A3DAC9E, 0x6AA3023E, 0xB82F56C5, 0xD11A0E54, 0x56F12D55, 0x088E8283, 0x5D77D604, 0x2E5B0380, 0xA78E78A7, 0x2D43043E, 0xF0C9699F, 0xB34FBFA4, 0xD7FA738E, 0x3A09E0B6, 0x19119791, 0xD2421305, 0x6BCBF281, 0x8219A12C, 0x20579838, 0x2F965246, 0xC29C4AB0, 0x9B262F30, 0xCD437C1A, 0x97DD473F, 0x205D75F8, 0xF2F09A4E, 0x064069A9, 0x2EC53A03, 0xEEDDE2B4, 0x9F71E68D, 0xC198424E, 0x7E6401DB, 0x5EF619B4, 0x3680579F, 0xB6C95B59, 0xAC65E7BC, 0x89305791, 0x1EBB2351, 0xBF672B8C, 0xDA24F077, 0x5FAFE955, 0x25E478F2, 0xB2A5A291, 0xF959448C, 0x58953ECA, 0x76F0AF91, 0x996843BB, 0x71F2C053, 0x6AB907C7, 0xB7219688, 0xB0EFB0C5, 0x6A522411, 0x58514F0F, 0x92860786};
// The color correct of a stage without a grade: a plain copy whose bytecode other copies share (ps_texture_a255)
inline constexpr uint32_t COLOR_CORRECT_UNGRADED[] = {0x99116E8E, 0xBCC20EE4};
// ps_focus_blur_pass1: the DoF's gaussian, and the focus blur's, which goes from a 1024x1024 copy of the scene through two 1024x512 targets back
// over the scene. The glow's level 0 is the second one.
inline constexpr uint32_t FOCUS_BLUR_PASS1[] = {0x3659FB11, 0x635D9CA6};
// ps_small_buf: an offscreen particle buffer over the scene (ONE/INV_SRC_ALPHA, the buffer's alpha is its transmittance)
inline constexpr uint32_t PARTICLE_COMPOSITE[] = {0xE608934F, 0x9E8360DB};
// fx_reflection_waterpool: the puddles, blended over the scene in consecutive draws after every other transparent object
inline constexpr uint32_t WATER[] = {0x67194A17, 0x4FC195C5};
// The screen effects' shaders that add their own color over the canvas: sys_diffuse, ps_diffuse_dither_a_4x4 and sys_modulatealpha.
// The HUD and others draw with them too.
inline constexpr uint32_t SCREEN_EFFECT_COLOR[] = {0x85067FE9, 0x4CE9E58F, 0xEB109354, 0x8C7C87AF};
// ps_render_fb, the last pass, and its _d93 (a white balance)
inline constexpr uint32_t RENDER_FB[] = {0xA8F2453C, 0x455A4B59};
inline constexpr uint32_t RENDER_FB_D93[] = {0x1C540C83, 0x8D4D0F94};
// Hide Gameplay UI keeps them: ps_render_fb, its _d93 and the videos
inline constexpr uint32_t HUD_PHASE_KEPT[] = {0xA8F2453C, 0x455A4B59, 0x1C540C83, 0x8D4D0F94, 0x42769B75, 0x262E5841, 0x5B3CAE09, 0xE37F7CC2, 0x549F26AA, 0x389D5057};
// Of the plain copy that copies the FXAA output into the output size target
inline constexpr uint32_t DEPTH_2D_COPY_VS = 0x3E35F20E;

// A pixel shader can be several of them
enum class Pass : uint32_t
{
   None = 0,
   VanillaSceneSource = 1u << 0,
   DepthPrepass = 1u << 1,
   FxaaInput = 1u << 2,
   Ssao = 1u << 3,
   DepthCopy = 1u << 4,
   Fxaa = 1u << 5,
   SsaoTest = 1u << 6,
   SsaoFilter = 1u << 7,
   SsaoUpsampling = 1u << 8,
   GlowPass0 = 1u << 9,
   GlowPass1 = 1u << 10,
   GlowPass1Chromatic = 1u << 11,
   GlowPass2 = 1u << 12,
   GlowPass2_5 = 1u << 13,
   PlainCopy = 1u << 14,
   ColorCorrect = 1u << 15,
   ColorCorrectUngraded = 1u << 16,
   ParticleComposite = 1u << 17,
   Water = 1u << 18,
   ScreenEffectColor = 1u << 19,
   RenderFB = 1u << 20,
   RenderFBD93 = 1u << 21,
   HudPhaseKept = 1u << 22,
   ObjectMotion = 1u << 23, // Of a pair of MotionVectorShaders.h
};

constexpr Pass operator|(Pass a, Pass b) { return Pass(uint32_t(a) | uint32_t(b)); }

constexpr bool Has(Pass passes, Pass wanted) { return (uint32_t(passes) & uint32_t(wanted)) != 0; }

inline constexpr std::pair<std::span<const uint32_t>, Pass> PASSES[] = {
   {VANILLA_SCENE_SOURCES, Pass::VanillaSceneSource},
   {DEPTH_PREPASS, Pass::DepthPrepass},
   {FXAA_INPUT, Pass::FxaaInput},
   {SSAO, Pass::Ssao},
   {DEPTH_COPY, Pass::DepthCopy},
   {FXAA, Pass::Fxaa},
   {SSAO_TEST, Pass::SsaoTest},
   {SSAO_FILTERS, Pass::SsaoFilter},
   {SSAO_UPSAMPLING, Pass::SsaoUpsampling},
   {GLOW_PASS0, Pass::GlowPass0},
   {GLOW_PASS1, Pass::GlowPass1},
   {GLOW_PASS1_CHROMATIC, Pass::GlowPass1Chromatic},
   {GLOW_PASS2, Pass::GlowPass2},
   {GLOW_PASS2_5, Pass::GlowPass2_5},
   {GLOW_COMPOSITE, Pass::PlainCopy},
   {COLOR_CORRECT, Pass::ColorCorrect},
   {COLOR_CORRECT_UNGRADED, Pass::ColorCorrectUngraded},
   {PARTICLE_COMPOSITE, Pass::ParticleComposite},
   {WATER, Pass::Water},
   {SCREEN_EFFECT_COLOR, Pass::ScreenEffectColor},
   {RENDER_FB, Pass::RenderFB},
   {RENDER_FB_D93, Pass::RenderFBD93},
   {HUD_PHASE_KEPT, Pass::HudPhaseKept},
};
} // namespace Hashes
