#pragma once

#include <array>
#include <cstdint>
#include <utility>

namespace KFP
{
   // Generated from the offline dgVoodoo hash maps: every 2.87.6 (ps_5_0) and 2.81.3
   // (ps_4_0) translation of the game's D3D9 pixel shaders. Each D3D9 blob (Game.exe VA) as {2.87.6, 2.81.3}.

   // Bloom bright pass: 0x936890 (alpha glow mask), 0x933830 (no mask, every captured frame)
   constexpr std::array<uint32_t, 4> bright_pass_pixel_shaders = {
      0x76585AAE, // 0x936890
      0x56D9D064,
      0x6B4C6F1F, // 0x933830
      0x715EB7B8,
   };

   // Bloom chain: 16-tap box down/up 0x931160, 4-tap down 0x933A18, 13-tap weighted blur 0x9358A0, other blurs 0x9317A0 /
   // 0x933100
   constexpr std::array<uint32_t, 10> bloom_blur_pixel_shaders = {
      0xE95AFB2C, // 0x931160
      0xF023D534,
      0xE38F7483, // 0x933A18
      0x0C78BB8C,
      0x0617C3CC, // 0x9358A0
      0x9C47A098,
      0x58D05C81, // 0x9317A0
      0x0AA65164,
      0x28DCFF28, // 0x933100
      0xE1EA9B8F,
   };

   // God rays: 8-tap radial blur toward the sun into the 1/4 res bloom target (6 draws per frame), 0x9354F0
   constexpr std::array<uint32_t, 2> god_rays_pixel_shaders = {
      0x75DFA531, // 0x9354F0
      0xF66BA3F6,
   };

   // Bloom composite (gameplay): scene + bloom * 1.5, 0x92FB00
   constexpr std::array<uint32_t, 2> composite_pixel_shaders = {
      0x677D201F, // 0x92FB00
      0xE53AD8BE,
   };

   // Bloom composite + ColorFilter: 0x930E08 (cutscenes), other variants 0x92F850 / 0x931AD0 / 0x932178
   constexpr std::array<uint32_t, 8> color_filter_pixel_shaders = {
      0x454374D9, // 0x930E08
      0xF88DE566,
      0xFC06C24C, // 0x92F850
      0x7FE5DD5B,
      0xA23AA8F2, // 0x931AD0
      0x6950F3BB,
      0x1A8D795D, // 0x932178
      0x457FAD09,
   };

   // DOF composite (cutscenes, CoC from the 384x384 Z map): 0x9347C0
   constexpr std::array<uint32_t, 2> dof_pixel_shaders = {
      0xCD77E7A6, // 0x9347C0
      0xA7C277B1,
   };

   // Screen-space distortion: 0x93CDB0, 0x93D808
   constexpr std::array<uint32_t, 4> distortion_pixel_shaders = {
      0x83B23AE7, // 0x93CDB0
      0x3D7B907F,
      0x7F57089E, // 0x93D808
      0x52819E12,
   };

   // Depth fog: 0x934088
   constexpr std::array<uint32_t, 2> depth_fog_pixel_shaders = {
      0x7961DDC7, // 0x934088
      0x498EABC7,
   };

   // Bink planar Y'CbCr (BT.601 limited range) to R'G'B': 0x94D6B8 (ps_2_0)
   constexpr std::array<uint32_t, 2> video_pixel_shaders = {
      0x2E7A77CA, // 0x94D6B8
      0xCE4B3CFA,
   };

   // The passes that read the scene copy (bright passes, bloom chain, composites, DOF), 2.87.6 hashes
   constexpr std::array<uint32_t, 13> post_pixel_shaders = {
      0x0617C3CC,
      0x1A8D795D,
      0x28DCFF28,
      0x454374D9,
      0x58D05C81,
      0x677D201F,
      0x6B4C6F1F,
      0x76585AAE,
      0xA23AA8F2,
      0xCD77E7A6,
      0xE38F7483,
      0xE95AFB2C,
      0xFC06C24C,
   };

   // The 2.81.3 translation of every pass above with its 2.87.6 twin (the same D3D9 blob), sorted by the 2.81.3 hash
   constexpr std::array<std::pair<uint32_t, uint32_t>, 18> pixel_shader_hashes_from_v281 = {{
      {0x0AA65164, 0x58D05C81},
      {0x0C78BB8C, 0xE38F7483},
      {0x3D7B907F, 0x83B23AE7},
      {0x457FAD09, 0x1A8D795D},
      {0x498EABC7, 0x7961DDC7},
      {0x52819E12, 0x7F57089E},
      {0x56D9D064, 0x76585AAE},
      {0x6950F3BB, 0xA23AA8F2},
      {0x715EB7B8, 0x6B4C6F1F},
      {0x7FE5DD5B, 0xFC06C24C},
      {0x9C47A098, 0x0617C3CC},
      {0xA7C277B1, 0xCD77E7A6},
      {0xCE4B3CFA, 0x2E7A77CA},
      {0xE1EA9B8F, 0x28DCFF28},
      {0xE53AD8BE, 0x677D201F},
      {0xF023D534, 0xE95AFB2C},
      {0xF66BA3F6, 0x75DFA531},
      {0xF88DE566, 0x454374D9},
   }};
} // namespace KFP
