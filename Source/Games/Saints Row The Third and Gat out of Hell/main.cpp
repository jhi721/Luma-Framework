#define GAME_SAINTS_ROW_THE_THIRD 1

#define DISABLE_AUTO_DEBUGGER 1
// Alpha to coverage, the motion vector draws and SMAA wrap the game's own draws, so they need "original_draw_dispatch_func".
#define ENABLE_POST_DRAW_DISPATCH_CALLBACK 1
// The UI's output clamp and alpha to coverage's sharpened alpha patch shader bytecode ("PatchShaderBytecodeSync"). The clone
// mode lets "OnDrawOrDispatch" swap the alpha to coverage variant in per draw; the UI's is bound with the shader.
#define LUMA_PATCH_BYTECODE_SYNC 1
#define LUMA_PATCH_SYNC_MODE_CLONE 1
// SMAA runs after the rl_hdr final composite, through the post-draw callback above.
#define ENABLE_SMAA 1
// SMAA's area texture without the U-shape smoothing (see Luma_SMAA_impl.hlsl)
#define SMAA_SMOOTH_U_SHAPES 0
// RCAS on the canvas after SMAA, or alone after the upscaler ("DrawTonemapWithSMAA")
#define ENABLE_RCAS 1
#define ENABLE_BLOOM 1
// A "Super Resolution" choice next to DLSS, FSR and XeSS, drawn in process on any GPU, on the same inputs. DLSS, FSR and XeSS run in
// the x64 helper of Core's SR bridge ("UseLumaSRBridge", see "SRBridge.h"): the game is 32-bit.
#define ENABLE_LUMA_TAA 1
// The motion vector draw key reads the draw's arguments ("last_draw_dispatch_data")
#define ENABLE_DRAW_DISPATCH_DATA_CACHE 1

#include "..\..\Core\core.hpp"
#include "..\..\External\WDK\includes\d3d11TokenizedProgramFormat.hpp"
#include "MotionVectorPatches.h"
#include "..\..\Core\includes\patched_draws.h"

// Saints Row: The Third (2011) and Saints Row: Gat out of Hell (2015), Volition CTG engine, native D3D11, both 32-bit.
// Not the 2020 Remastered (separate project, different engine revision).
//
// Frame (DevKit, SR3): FP16 scene (MSAA up to 8x, resolved before the tonemap) -> rl_hdr final composite
// straight into the r8g8b8a8 swapchain -> [diffusion DoF] -> distortion -> rl_prim_2d UI, all on display-encoded data.
// Gat out of Hell is a Saints Row IV engine build: it ships Saints Row IV's rl_hdr finals, brightpass, UI and Bink shaders
// byte-for-byte (distortion and DoF moved into the final). Game-specific shaders have distinct hashes, so their lists are
// merged, and each final's table row carries its own bindings; the executable only selects what must be known before
// any draw (g_gat_out_of_hell).

namespace
{
   bool g_gat_out_of_hell = false; // From the executable name, in DllMain

   // User settings, persisted in the [Luma] config section.
   bool g_luma_msaa_enable = true; // HDR-aware MSAA resolve and alpha to coverage on alpha-tested materials
   bool g_smaa_enable = true;
   bool g_smaa_t2x = false; // SMAA T2x, on the motion vector draws' jitter and motion vectors. Off without SMAA, or with an upscaler
   float g_rcas_sharpness = 0.f;
   bool g_luma_bloom_enable = true;
   bool g_gtao_enable = true;
   // GT-VBAO's visibility bitmask main pass instead of XeGTAO's horizons (see "RunXeGTAO"); prefilter, denoise and the b9 knobs stay XeGTAO's
   bool g_gtvbao_enable = false;
   bool g_hide_ui = false; // Session-only, so a restart never comes back without a HUD.

   // The Volition "vint" UI draws through these rl_prim_2d / rl_prim_2d_tex pixel shaders (both variants of each); the
   // Bink video has its own rl_prim_2d_bink shaders and stays visible. rl_prim_2d is shared, rl_prim_2d_tex differs (SR3, GooH).
   const std::unordered_set<uint32_t> ui_pixel_shaders = {0xDF5FED78, 0x1606534E, 0xD62DC04B, 0x7F4E5237, 0x901E0D91, 0x079F6BD4};
   // rl_prim_2d_tex_s_01 (Gat out of Hell's 0x901E0D91, as Saints Row IV's; Saints Row: The Third's 0xD62DC04B) and rl_prim_2d_s_01
   // (0xDF5FED78), sorted: vanilla drew them onto the 8-bit UNORM swapchain, which clamped their output to [0,1] before blending; Luma's
   // is FP16, where a tint above 1 or an additive element went on unclamped. Their o0 is saturated in bytecode, as that target did
   // ("DXBC::ClampOutput0" in "PatchShaderBytecodeSync").
   constexpr uint32_t ui_clamp_pixel_shaders[] = {0x901E0D91, 0xD62DC04B, 0xDF5FED78};

   // rl_bokeh_sprite_01: the bokeh depth of field's sprites, added onto the output after the finals (see "DrawBlendLimited")
   constexpr uint32_t bokeh_sprite_pixel_shader = 0x4DDED58A;

   // How a draw onto the output combines with it, for "DrawBlendLimited": the vint UI's render modes additive / additive_alpha
   // (dest + src), subtractive (dest - src); multiply and plain alpha blending stay within the target's range.
   enum class OutputBlend
   {
      Other,
      Additive,
      Subtractive,
   };
   constexpr OutputBlend GetOutputBlend(const D3D11_RENDER_TARGET_BLEND_DESC& rt)
   {
      if (!rt.BlendEnable || (rt.RenderTargetWriteMask & (D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE)) == 0 || rt.DestBlend != D3D11_BLEND_ONE)
         return OutputBlend::Other;
      if (rt.BlendOp == D3D11_BLEND_OP_ADD)
         return OutputBlend::Additive;
      return rt.BlendOp == D3D11_BLEND_OP_REV_SUBTRACT ? OutputBlend::Subtractive : OutputBlend::Other;
   }
   static_assert(GetOutputBlend({TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL}) == OutputBlend::Additive);
   static_assert(GetOutputBlend({TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL}) == OutputBlend::Additive);
   static_assert(GetOutputBlend({TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL}) == OutputBlend::Subtractive);
   static_assert(GetOutputBlend({TRUE, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL}) == OutputBlend::Other);
   static_assert(GetOutputBlend({TRUE, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL}) == OutputBlend::Other);
   static_assert(GetOutputBlend({FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL}) == OutputBlend::Other);
   static_assert(GetOutputBlend({TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALPHA}) == OutputBlend::Other);

   // The rl_hdr final composites (exe technique names in brackets), which write the swapchain: SMAA runs right after them.
   // bloom_slot: the native bloom input Luma bloom is bound over (0 = none, PostProcess 0). depth_slot: the single-sample R24
   // scene depth for SMAA predication, which SR3 leaves bound through its finals and Gat out of Hell's read for their DoF.
   struct TonemapPixelShader
   {
      uint32_t hash;
      const char* name;
      UINT bloom_slot;
      UINT depth_slot;
   };
   constexpr TonemapPixelShader tonemap_pixel_shaders[] = {
      {0xDD93F990, "SR3 rl_hdr_13 [composite_final] (LUT)", 5, 14},
      {0x8829E2EA, "SR3 rl_hdr_09 [composite_final_no_lut]", 5, 14},
      {0x7B539B2E, "SR3 rl_hdr_08 [composite_no_tonemapping] (PostProcess 0)", 0, 14},
      {0xED6DDA24, "GooH rl_hdr_09 [final] (PostProcess 1/2)", 6, 5},
      {0xD742C62C, "GooH rl_hdr_10 [final_no_lut]", 6, 5},
      {0x966367E4, "GooH rl_hdr_08 [final_diffracted]", 6, 5},
      {0x9F1F6557, "GooH rl_hdr_06 [final_no_lut_diffracted]", 6, 5},
      {0xC235DDDD, "GooH rl_hdr_05 [no_tonemapping] (PostProcess 0)", 0, 5},
   };

   // Luma bloom pyramid (MELE's widths). No energy constant: the native combine sums three levels and the finals divide
   // bloom by 3, so vanilla shows their mean, and the pyramid's mips are energy-preserving means too.
   constexpr int kBloomMips = 6;
   constexpr float kBloomSigmas[kBloomMips] = {1.5f, 2.f, 2.f, 2.f, 2.f, 1.f};

   // The native bloom passes whose constants the Luma prefilter replays (Luma_Bloom_impl.hlsl), after the source
   // downsample below.
   // The brightpasses: SR3 rl_hdr_12 (vc0 c26 Bloom_curve_values) and GooH rl_hdr_prep_08 (vc0 c22), both vc4 c1 Tint_color.
   constexpr uint32_t bloom_brightpass_pixel_shaders[] = {0x87F73DF4, 0x12F9FD30};
   constexpr uint32_t bloom_combine_pixel_shader = 0x52563AB4; // SR3 rl_hdr_11, GooH rl_hdr_prep_07: vc4 c1 Tint_color

   // Snapshots the pixel shader cbuffer bound at `slot` into `copy`, on the GPU. The game re-uploads the same vc0 / vc4
   // buffers for every pass, so a later pass sees an earlier pass's constants only through a copy.
   void CopyBoundPSConstantBuffer(ID3D11Device* device, ID3D11DeviceContext* device_context, UINT slot, com_ptr<ID3D11Buffer>& copy)
   {
      com_ptr<ID3D11Buffer> cb;
      device_context->PSGetConstantBuffers(slot, 1, &cb);
      if (!cb)
         return;
      D3D11_BUFFER_DESC cb_desc;
      cb->GetDesc(&cb_desc);
      D3D11_BUFFER_DESC copy_desc = {};
      if (copy)
      {
         copy->GetDesc(&copy_desc);
      }
      if (copy_desc.ByteWidth != cb_desc.ByteWidth)
      {
         copy.reset();
         copy_desc = cb_desc;
         copy_desc.Usage = D3D11_USAGE_DEFAULT;
         copy_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
         copy_desc.CPUAccessFlags = 0;
         copy_desc.MiscFlags = 0;
         copy_desc.StructureByteStride = 0;
         device->CreateBuffer(&copy_desc, nullptr, &copy);
      }
      if (copy)
      {
         device_context->CopyResource(copy.get(), cb.get());
      }
   }

   // The frame's first rl_downsample_02 makes the quarter-res brightpass source (960x540 at 4K): a 16-tap box times its vc4 Tint_color (b6).
   constexpr uint32_t downsample_pixel_shader = 0x27064754;
   constexpr uint32_t blur_pixel_shader = 0x378BA268; // rl_gaussian_blur_01, the bloom levels' separable blur
   // The scene's first post passes: god rays (their mask, when drawn), else that downsample. They end a motion vector frame.
   constexpr uint32_t god_rays_mask_pixel_shader = 0xDD8853F9;
   // Every pixel shader of Saints Row IV's post process families (rl_hdr_prep, rl_god_rays, rl_distortion, rl_motion_blur,
   // rl_depth_of_field, rl_diffusion_depth_of_field, rl_downsample*, rl_filter_invalid_hdr, rl_custom_screen_fx, rl_lut_blend, rl_hdr,
   // rl_hdr_prince; Gat out of Hell's are a subset) and Saints Row: The Third's own rl_hdr (NOTES.md D-12): whichever comes first after
   // the material target's copy into the post scene ends the motion vector frame (the upscaler then runs before it). Some also run mid
   // scene (the downsamples), hence the copy condition.
   const std::unordered_set<uint32_t> post_process_pixel_shaders = {
      0x07BE3368,
      0xAB9CD83F,
      0x47FE8484,
      0xFC430199,
      0x5F9A6C58,
      0x8EFF90D5, // rl_custom_screen_fx
      0x6C8C1B18,
      0x9D995971, // rl_depth_of_field
      0x80CC0BE3,
      0xE68D094B,
      0xDF6B7D0A,
      0xCBF94F4E,
      0x3E6FB3F8,
      0xF76FA615, // rl_diffusion_depth_of_field
      0xF9A739DF,
      0x47272E90,
      0x54F83BC2,
      0xB8182724,
      0xB0FA89F4,
      0xE9E18958,
      0x8957630A, // rl_distortion
      0x7426FCE6,
      0x27064754,
      0x14B55F49,
      0x0EBB3B4F, // rl_downsample, _2x2, _fast
      0x6C9D7D5C, // rl_filter_invalid_hdr
      0x461390F2,
      0xDD8853F9, // rl_god_rays
      0xC235DDDD,
      0x9F1F6557,
      0xFEE7D6DC,
      0x966367E4,
      0xED6DDA24,
      0xD742C62C, // rl_hdr
      0xF03A6DC3,
      0x9113BBFC,
      0x3F43F01B,
      0xFFD2B4DB,
      0x52563AB4,
      0x12F9FD30, // rl_hdr_prep
      0x8ED48FDF,
      0x7DCC8A34,
      0xD501C191,
      0x8D1F6BBB,
      0x7FC325C0,
      0xE9664111, // rl_hdr_prince
      0xCD584570, // rl_lut_blend
      0xAE7986CC,
      0xA05B432B,
      0xA0ACCB08,
      0x36BEC2DE,
      0x4608446A, // rl_motion_blur
      0x497F6D83,
      0x59D87743,
      0x79FC0DB1,
      0x7B539B2E,
      0x841AD466,
      0x87F73DF4,
      0x8829E2EA,
      0xDD93F990,
      0xED003241, // Saints Row: The Third's rl_hdr
   };
   // The sun shadow terms (clb_projector_01..04, _cheap_s_01; the same shaders as Saints Row IV, offline census): they make their screen
   // UV from NDC and rebuild the position from it on the jittered G-buffer depth, so their patch takes the jitter out of that position
   // (see "MotionVectorPatches::PatchPositionJitterPixelShader", Saints Row IV's NOTES.md D-6)
   constexpr uint32_t position_jitter_pixel_shaders[] = {0x1651758C, 0x5F2068F4, 0x71CC87AA, 0xB2A84B7A, 0xC4A32DC0};

   // XeGTAO over rl_ssao_singleframe_calculate (SSAO_Level 2/3, Ambient Occlusion Medium/High), the same shader in both
   // games. Its 4 draws (one AO channel each, into a half-res target: r16g16b16a16_float in SR3, r8g8b8a8_unorm in the
   // Saints Row IV engine until Luma's format upgrade reaches it) become one XeGTAO run at the first draw (at the
   // target's size, the depth's with an upscaler or GT-VBAO, see "RunXeGTAO"), copied into the target (created without UAV
   // bind); the native blur and apply stay. Level 1 (multiframe) stays native.
   constexpr uint32_t ssao_singleframe_calculate_pixel_shader = 0x624BF56D;
   constexpr UINT gtao_knobs_cb_slot = 9; // "LumaGTAO" in "Luma_SR3_XeGTAO.hlsl" (b11 is Core's "DrawBloom")
   // DEV/TEST calibration knobs, not persisted. Both powers are measured against the native SSAO (NOTES.md "Measurements").
   float g_gtao_final_value_power = 2.0f;
   float g_gtao_radius_override = 0.f;        // > 0 overrides the shader's EFFECT_RADIUS (metres)
   float g_gtao_thin_occluder_override = 0.f; // > 0 overrides the shader's THIN_OCCLUDER_COMPENSATION
   float g_gtvbao_final_value_power = 0.9f;
#if DEVELOPMENT
   int g_gtao_debug_view = 0; // 0=off 1=depth gradient 2=normals 3=AO x8 4=edges
   // A/B of the upscaler mode (see "RunXeGTAO"): 0 = auto (with an upscaler), 1 = off, 2 = on
   int g_gtao_noise_per_frame = 0;
   int g_gtao_single_denoise = 0;
   int g_gtao_full_res = 0;
#endif

   // The material-pass pixel shaders that alpha test (discard on "Alpha_Threshold", one render target: the MSAA scene) and end
   // in "mul o0.xyzw, rX.xyzw, cb4[1].xyzw", from a census of every shader in each game's packfile: grass, tree cards,
   // billboards, windows, decals, cloth (and Gat's wings). Stipple-only discards (inferred-lighting translucency), the
   // G-buffer pass and the alpha tests that output black are left out. SR3 has 87, Gat out of Hell 96, 53 of them shared;
   // all keep Alpha_Threshold at cb4[8].x.
   const std::unordered_set<uint32_t> alpha_test_material_pixel_shaders = {
      0x010DDE81,
      0x0699750F,
      0x071F8026,
      0x082A8803,
      0x09BDCB94,
      0x0A6A298B,
      0x0B0E36DF,
      0x0DAC0BB0,
      0x0EE9D694,
      0x0F84B0E3,
      0x10559F48,
      0x17C86D7C,
      0x187B6D2D,
      0x1BA845B8,
      0x1D3989CD,
      0x1E9AF93B,
      0x1FC6A4F0,
      0x2329F8C9,
      0x28E33A73,
      0x34512637,
      0x348A19F8,
      0x34DD8FFA,
      0x36361FCD,
      0x3926C52C,
      0x3927F339,
      0x3D396FFC,
      0x436AA234,
      0x43CFBFEB,
      0x45B82576,
      0x460DF859,
      0x488AB704,
      0x4F9F1C2B,
      0x50F49B4B,
      0x50FFA155,
      0x54C8D58A,
      0x55681AE7,
      0x57BE3F86,
      0x5EAE4FD3,
      0x5F2800D7,
      0x61DF4BD4,
      0x64F26798,
      0x65B338A4,
      0x672D46C7,
      0x69ED87C0,
      0x6B2E5D5B,
      0x6F3A0FE7,
      0x70C2F157,
      0x71FC661A,
      0x72517A56,
      0x74270DA5,
      0x742F80EA,
      0x76E1E768,
      0x77724E60,
      0x780F8B04,
      0x79E37859,
      0x809B0300,
      0x80D33059,
      0x833CD6A5,
      0x84287F32,
      0x84FAC0DF,
      0x85EC8716,
      0x8A0C53E5,
      0x8A3FC234,
      0x8DC4AF69,
      0x918A9AC1,
      0x91CAD2FE,
      0x923D49AD,
      0x92BC1987,
      0x940E7C28,
      0x9701DA6B,
      0x98A636E4,
      0x9A0A0553,
      0x9A2323CE,
      0x9DB4E43A,
      0xA020BA98,
      0xA0480456,
      0xA41B183F,
      0xA5094A75,
      0xA54A6B81,
      0xA6A30C1E,
      0xA843D80F,
      0xA8A4A7B3,
      0xA902D17F,
      0xA9514F36,
      0xAA272E4B,
      0xAD5FCF8A,
      0xAD7FF76B,
      0xAF992C34,
      0xAFB33818,
      0xB6D050A7,
      0xB8C52156,
      0xB9838FF5,
      0xBBDA187A,
      0xC0D0F0D3,
      0xC69A47EA,
      0xC791FDC5,
      0xC9C139B8,
      0xCA348258,
      0xCDEACE0D,
      0xCE4B50AE,
      0xD04D05A1,
      0xD1C75010,
      0xD2F109D8,
      0xD3611545,
      0xD415EE68,
      0xD79D6A07,
      0xD7CFEE76,
      0xD8650F52,
      0xDB03C7EE,
      0xDE2A1AE0,
      0xDFD02DBF,
      0xE07333BF,
      0xE22569C5,
      0xE27142E3,
      0xE600CCBE,
      0xE60D4E15,
      0xE833B238,
      0xE84D2FA2,
      0xE84FE71D,
      0xEA0D8390,
      0xED3EC9C6,
      0xF0966B85,
      0xF2EFDC51,
      0xF355F7F4,
      0xF4759E94,
      0xF677A415,
      0xF8041F13,
      0xF808D65F,
      0xF88CA20F,
      0xFC5E882F,
   };
#if DEVELOPMENT
   bool g_smaa_predication = true;
   bool g_smaa_edges_debug = false; // show SMAA's edges instead of the frame
   uint32_t g_msaa_resolves_this_frame = 0;
   uint32_t g_msaa_resolves_last_frame = 0;
   // Which rl_hdr final the game drew last, and how many finals the last frame contained.
   uint32_t g_final_perm = 0;
   uint32_t g_finals_this_frame = 0;
   uint32_t g_finals_last_frame = 0;
   // Native bloom constants readout: true inside the brightpass-to-combine window, where the blur / downsample vc4 are
   // copied. The staging copies live in bloom_readouts (read a frame late with DO_NOT_WAIT, so it never stalls).
   bool g_in_bloom_chain = false;

   // Native SSAO constants readout (XeGTAO calibration): vc0 of the frame's first calculate draw, read a frame late through
   // a staging copy and formatted into g_ssao_readout. Layout: c0.x ssao_fade_parameter, c1-c4 ssao_inv_proj (rows, applied as
   // ndc.x*c1 + ndc.y*c2 + depth*c3 + c4), c5.xy ssao_projection_scales, then ssao_sample_radius_reference at c18.x
   // (singleframe) or c14.x with ssao_temporal_falloff at c19.xy (multiframe).
   constexpr uint32_t ssao_multiframe_calculate_pixel_shader = 0x1D8BB773; // SSAO_Level 1

   uint32_t g_ssao_perm_this_frame = 0; // calculate shader whose vc0 was copied this frame
   uint32_t g_ssao_staging_perm = 0;    // ... and the one the staging copy holds
   uint32_t g_ssao_perm = 0;            // ... and the one "g_ssao_vc0" was read from
   uint32_t g_ssao_calculate_draws_this_frame = 0;
   uint32_t g_ssao_calculate_draws_last_frame = 0;
   float g_ssao_vc0[20][4] = {};
   float g_ssao_vc0_logged[20][4] = {};
   char g_ssao_readout[2048] = {}; // the formatted g_ssao_vc0, shown in the DEV panel and logged
   uint32_t g_ssao_frames_since_log = 0;
   uint32_t g_mv_tiebreak_collisions_last_frame = 0; // See "PatchedDraws::CountTieBreakCollisions"

   // Hashes only the MCP's shader tags and counters use (see "OnInit"; NOTES.md, NOTES_pipeline.md)
   constexpr uint32_t video_pixel_shaders[] = {0xC917553E, 0x11B77605};   // Bink: SR3, GooH
   constexpr uint32_t god_rays_blur_pixel_shader = 0x461390F2;            // rl_god_rays_01
   constexpr uint32_t bokeh_compute_shaders[] = {0xBCE82A4E, 0xB1E04423}; // rl_bokeh_cs_00: SR3, GooH
   constexpr uint32_t bokeh_sprite_02_pixel_shader = 0x264E28D8;          // rl_bokeh_sprite_02
   constexpr uint32_t distortion_01_pixel_shader = 0xE9E18958;            // rl_distortion_01 (always runs)
   constexpr uint32_t distortion_02_pixel_shader = 0x8957630A;            // rl_distortion_02
   // rl_ssao_singleframe_blur_02 / _01, rl_ssao_singleframe_apply, rl_ssao_multiframe_apply (SR3)
   constexpr uint32_t ssao_blur_apply_pixel_shaders[] = {0x77A123E3, 0x8D425B02, 0x7D6C06A3, 0xCBC451A1};

   // Per frame counts for the MCP, the last complete frame's in "g_frame_counts_last_frame"
   struct FrameCounts
   {
      uint32_t position_jitter_draws = 0;  // "DrawWithPositionJitter"
      uint32_t blend_limited_ui_draws = 0; // "DrawBlendLimited"
      uint32_t blend_limited_bokeh_draws = 0;
      uint32_t bokeh_dispatches = 0;
      uint32_t distortion_01_draws = 0;
      uint32_t distortion_02_draws = 0;
      uint32_t sr_draws = 0;
      uint32_t sr_failures = 0; // The output texture or the upscaler's draw failed (back to SMAA)
      uint32_t mv_fills = 0;
      uint32_t alpha_mv_draws = 0; // Alpha blended forward draws with their own motion vectors ("DrawWithMotionVectors")
      uint32_t reactive_draws = 0;
      uint32_t reactive_decal_skips = 0; // Blended draws without a mask for their depth bias (decals, see "DrawWithJitter")
      // Motion vector draws not taken as the camera: their projTM has no perspective (see "DrawWithMotionVectors")
      uint32_t mv_flat_cameras = 0;
      uint32_t gtao_half_res_runs = 0;
      uint32_t gtao_full_res_runs = 0;
      uint32_t gtvbao_runs = 0;
   };
   FrameCounts g_frame_counts_this_frame;
   FrameCounts g_frame_counts_last_frame;
#endif

   // Motion vectors for the upscalers (the game renders none, see "MotionVectorPatches.h"): the main material pass draws every object
   // with patched shaders that also write an extra target, the vertex shader's second run reading the object's previous frame vc2 / vc3.
#if DEVELOPMENT
   bool g_mv_enable = false;
   int g_mv_debug_view = 0;          // Core's debug draw of 1 the motion vector target, 2 the reactive mask (see "OnPresent")
   bool g_mv_force_jitter = false;   // The projection jitter without an upscaler
   bool g_mv_disable_jitter = false; // No projection jitter under the upscaler (A/B of jitter-dependent artifacts)
   // Alpha blended forward draws write their own motion vectors (see "DrawWithMotionVectors")
   bool g_mv_alpha_motion_vectors = true;
   // FSR's and Luma TAA's reactive and transparency & composition masks from the scene's blended forward draws (see
   // "MotionVectorPatch::PatchPixelShaderReactive")
   bool g_sr_reactive_enable = true;
   float g_sr_reactive_scale = 1.f;      // The blended draws' reactivity, scaled (AMD's default 1)
   float g_sr_reactive_threshold = 0.5f; // Under it 0, over it 0.9 (AMD's 0.2; Mass Effect 2007's 0.5: lower shakes static glows); 0: the scaled reactivity
   // A/B of the motion vector path's CPU and GPU savings (see "PatchedDraws::ObjectConstants", synced at present,
   // "mv_vertex_shader_read_sizes", "mv")
   bool g_mv_buffer_filter = true;
   bool g_mv_constants_pool = true;
   bool g_mv_read_sizes = true;
   bool g_mv_half_float = true;
   bool g_bound_state_tracking = true; // See "PatchedDraws::BoundStates" (synced at present)
   bool g_bound_state_check = false;   // The tracked states against the bound ones ("mv.bound_state_mismatches")
   uint32_t g_bound_state_mismatches_last_frame = 0;
#else
   constexpr bool g_sr_reactive_enable = true;
   constexpr float g_sr_reactive_scale = 1.f;
   constexpr float g_sr_reactive_threshold = 0.5f;
   constexpr bool g_mv_enable = false;
   constexpr bool g_mv_force_jitter = false;
   constexpr bool g_mv_disable_jitter = false;
   constexpr bool g_mv_alpha_motion_vectors = true;
   constexpr bool g_mv_buffer_filter = true;
   constexpr bool g_mv_constants_pool = true;
   constexpr bool g_mv_read_sizes = true;
   constexpr bool g_mv_half_float = true;
#endif
   // The frames an intermediate target stays unused before "OnPresent" releases it: SMAA's (the upscaler replaces it) and its
   // snapshot's (with RCAS too), the reactive masks, SMAA T2x's frames and the blend limit's copy
   constexpr uint32_t idle_release_frames = 600;

   // A patched pixel shader's kind, each cached apart (see "GetMotionVectorShader"): the motion vector patch, the sun shadow terms'
   // jitter removal ("position_jitter_pixel_shaders"), FSR's masks at "MotionVectorPatches::reactive_slot" (see "DrawWithJitter",
   // "PIXEL_SHADER_MASK" + its "MotionVectorPatch::ReactiveMode"), or an alpha blended draw's motion vectors without a mask
   // ("ReactiveMode::ALPHA_MOTION_VECTORS" without a mask target, see "DrawWithMotionVectors")
   using PixelShaderPatch = uint8_t;
   constexpr PixelShaderPatch PIXEL_SHADER_MOTION_VECTORS = 0;
   constexpr PixelShaderPatch PIXEL_SHADER_POSITION_JITTER = 1;
   constexpr PixelShaderPatch PIXEL_SHADER_MASK = 2;
   constexpr PixelShaderPatch PIXEL_SHADER_ALPHA_MOTION_VECTORS = PIXEL_SHADER_MASK + uint8_t(MotionVectorPatch::ReactiveMode::PREMULTIPLIED) + 1;
   constexpr size_t pixel_shader_patch_count = PIXEL_SHADER_ALPHA_MOTION_VECTORS + 1;
} // namespace

// Everything that holds a device object, so it is released with its device.
struct SaintsRowTheThirdGameDeviceData final : public GameDeviceData
{
   // A texture and the views made of it (each null when not made), released together with "= {}"
   struct TextureViews
   {
      com_ptr<ID3D11Texture2D> texture;
      com_ptr<ID3D11RenderTargetView> rtv;
      com_ptr<ID3D11ShaderResourceView> srv;
      com_ptr<ID3D11UnorderedAccessView> uav;
   };

   // SMAA and RCAS input: a snapshot of the gamma canvas (SMAA writes the canvas, so it cannot also sample it; its blend filters the
   // snapshot in linear light itself). Recreated when the canvas size or format changes. With RCAS on after SMAA, the snapshot is
   // retaken from SMAA's output and RCAS sharpens it back into the canvas.
   TextureViews smaa_gamma;
   com_ptr<ID3D11UnorderedAccessView> smaa_predication_uav;
   com_ptr<ID3D11ShaderResourceView> smaa_predication_srv;
   // The frames SMAA and the snapshot's users (SMAA or RCAS) last ran, for "idle_release_frames"
   uint32_t smaa_frame = 0;
   uint32_t snapshot_frame = 0;
   // SMAA T2x: fixed at present for the next frame like "sr_active". The jitter phase of this frame (-1 without), the antialiased linear
   // frames of the two phases, and the frame the last one was written
   bool t2x_active = false;
   int t2x_phase = -1;
   std::array<TextureViews, 2> t2x_frames;
   uint32_t t2x_frame = 0;

   // The output before an additive or subtractive draw, and the blend op MIN / MAX states that limit it (see "DrawBlendLimited"), and
   // the frame the copy was last taken, for "idle_release_frames"
   TextureViews blend_limit_base;
   uint32_t blend_limit_frame = 0;
   com_ptr<ID3D11BlendState> blend_limit_states[2];
   // The UI and bokeh sprite draws' last render target view (not referenced, only compared; reset at present, before the swapchain can
   // change) and whether it's a back buffer
   ID3D11RenderTargetView* output_rtv = nullptr;
   bool output_rtv_back_buffer = false;

   // Alpha to coverage: the last render target view (held, so its address can't come back as another view; released at present) and
   // whether it's 4x+ MSAA, and each game blend state's alpha to coverage version (null: the game's blends, no alpha to coverage), the
   // game's held so its address can't come back as another state
   std::shared_mutex a2c_mutex;
   com_ptr<ID3D11RenderTargetView> a2c_rtv;
   bool a2c_rtv_msaa = false;
   std::unordered_map<ID3D11BlendState*, std::pair<com_ptr<ID3D11BlendState>, com_ptr<ID3D11BlendState>>> a2c_blend_states;

   // GPU copy of the final composite's vc4 (Tint_saturation c0, Tint_color c1). The game's eye-adaptation exposure lives in
   // Tint_color (measured 0.20-0.33, grey), applied only in the composite, so the MSAA scene is unexposed; the weighted
   // resolve reads last frame's copy to weight samples in the displayed exposure. Copied only while Luma MSAA is on; null
   // until then (the resolve shader falls back to a box resolve on the zeroed binding).
   com_ptr<ID3D11Buffer> composite_tint_cb;
   // The game resolved an MSAA scene this frame / last frame (its Anti-Aliasing display setting)
   bool msaa_scene_resolved = false;
   bool msaa_scene = false;
   // "DrawUpscaler" made a new upscaler output texture (see there)
   bool sr_output_recreated = false;
   // An upscaler is picked, hasn't failed (it then gives way to SMAA until picked again) and the scene isn't the game's MSAA one (no
   // motion vectors there: the upscaler steps aside while it lasts). Fixed at present for the whole frame: a selection made after the
   // motion vector state was set would otherwise run the upscaler, XeGTAO and post on mixed state
   bool sr_active = false;
   // The upscaler drew the last frame (while the SR bridge's helper starts, the frames it skips would reach the screen jittered)
   bool mv_jitter_allowed = false;
   // "sr_active" after a frame the upscaler drew ("mv_jitter_allowed"), fixed at present: only then the scene jitters (with the
   // upscaler ready, see the scene open), XeGTAO's noise cycles and the mip bias goes negative
   bool sr_temporal = false;

   // GPU copies of the native bloom's constants, taken at their own draws earlier in the same frame: the brightpass vc0
   // (bound at b0 for the prefilter) and vc4 (b4), the combine vc4 (b5) and the source downsample vc4 (b6). Copied only
   // while Luma bloom is on (always in DEVELOPMENT, for the readout); null until those passes first draw.
   com_ptr<ID3D11Buffer> bloom_brightpass_vc0_cb;
   com_ptr<ID3D11Buffer> bloom_brightpass_vc4_cb;
   com_ptr<ID3D11Buffer> bloom_combine_vc4_cb;
   com_ptr<ID3D11Buffer> bloom_source_downsample_vc4_cb;
   bool bloom_source_downsampled = false;

   // XeGTAO scratch.
   bool gtao_tried_this_frame = false;               // the frame's first calculate draw has run
   bool gtao_ran_this_frame = false;                 // ... and XeGTAO wrote all four channels, skip the other three
   com_ptr<ID3D11Texture2D> gtao_depth_mips_texture; // R32F view-space depth pyramid, 5 mips
   com_ptr<ID3D11UnorderedAccessView> gtao_depth_mip_uavs[5];
   com_ptr<ID3D11ShaderResourceView> gtao_depth_mips_srv;
   com_ptr<ID3D11UnorderedAccessView> gtao_working_uavs[2]; // R8G8_UNORM AO + edges ping-pong
   com_ptr<ID3D11ShaderResourceView> gtao_working_srvs[2];
   com_ptr<ID3D11Texture2D> gtao_final_texture; // copy source for the game's target, in the target's format
   com_ptr<ID3D11UnorderedAccessView> gtao_final_uav;
   // The size and format the set was built for, kept even when the allocation failed: a null set then means "failed", and
   // a 32-bit process does not retry (and fragment its address space) every frame.
   uint32_t gtao_width = 0;
   uint32_t gtao_height = 0;
   DXGI_FORMAT gtao_format = DXGI_FORMAT_UNKNOWN;
   com_ptr<ID3D11Buffer> gtao_knobs_cb; // dynamic, rewritten every run (the noise index changes per frame with an upscaler)

   // Motion vectors: shaders patched on first use, by original hash (null on failure), and the target (sized like the scene; every
   // blend state writes it, unblended but for the alpha blending ones, see "OnCreateBlendState")
   std::shared_mutex mv_mutex;
   std::unordered_map<uint32_t, com_ptr<ID3D11VertexShader>> mv_vertex_shaders;
   std::array<std::unordered_map<uint32_t, com_ptr<ID3D11PixelShader>>, pixel_shader_patch_count> mv_pixel_shaders; // By "PixelShaderPatch"
   // An upscaler input (SR bridge shared, see "SRBridge::CreateSharableTexture"). The UAV is null without typed UAV loads of its format
   // (then no fill); the SRV is SMAA T2x's velocity
   TextureViews mv;
   uint32_t mv_fill_frame = UINT32_MAX; // The frame the fill last ran: this one, SMAA T2x's motion vectors are whole (not the marker)
   // The frame's G-buffer depth (taken at the frame start): the upscaler's depth and the camera motion fill's (see
   // "Luma_SR3_MotionVectorFill.hlsl"; when the fill will run, the frame start marks the target with the fill's marker)
   com_ptr<ID3D11ShaderResourceView> mv_frame_depth;
   bool mv_fill_pending = false;
   bool mv_markers_filled = false; // The fill ran before the frame's first alpha blended motion vector draw (see "DrawWithMotionVectors")
   com_ptr<ID3D11Buffer> mv_fill_buffer;
   // FSR's and Luma TAA's reactive and transparency & composition masks (texture and UAV each, upscaler inputs shared like "mv"), written
   // by the fill from "target": what the blended forward draws wrote (x reactive, y transparency & composition; max blended, see
   // "OnCreateBlendState"; texture, RTV and SRV). Sized like the motion vector target.
   struct ReactiveMasks
   {
      TextureViews reactive;
      TextureViews transparency;
      TextureViews target;
   };
   ReactiveMasks mv_reactive;
   bool mv_reactive_written = false; // This frame's fill wrote the masks
   uint32_t sr_reactive_frame = 0;   // The frame the masks were last made or written, for "idle_release_frames"
   // A frame starts at its first material draw (clearing the target) and ends at the first post pass. Only material draws after a
   // G-buffer draw and before that post pass qualify: later full-size opaque draws would restart it.
   bool mv_frame_ended = true;
   bool mv_scene_open = false;
   std::atomic<bool> mv_active = false; // Motion vectors and jitter this frame: an upscaler is active, SMAA T2x, or the DEV toggle (set at present)
   // The material pass target, from the previous frame: only draws into it get motion vectors. The lighting pass draws into a buffer
   // of the same size and format. The game copies the material target into the first post pass's t0 (grab_scene_color; forward draws
   // go there), so it's that copy's source.
   com_ptr<ID3D11Resource> mv_scene_color;
   bool mv_scene_color_wanted = false; // Since the last G-buffer draw, until the first downsample
   // The last resource copy since the G-buffer (not referenced, only compared)
   uint64_t mv_scene_copy_source = 0;
   uint64_t mv_scene_copy_dest = 0;
   bool mv_scene_copied = false; // This frame's material target copy happened
   // The projection jitter (pixels, +y down), chosen when the G-buffer opens the scene; its NDC offset is at VS
   // "MotionVectorPatches::jitter_slot" of every mesh draw depth tested against the scene until the first post pass
   std::array<float, 2> mv_jitter = {};
   std::array<float, 2> mv_jitter_ndc = {}; // The same offset in NDC (y up), as the jitter buffer holds it
   com_ptr<ID3D11Buffer> mv_jitter_buffer;
   std::array<uint32_t, 2> mv_render_size = {}; // The scene's pixels
   // The game's blend and depth stencil states, vc2, vertex buffer 0 and index buffer as last bound, and whether the jitter buffer
   // is still bound at VS "MotionVectorPatches::jitter_slot" (reset when the scene opens), so the draw hooks don't query them
   PatchedDraws::BoundStates<MotionVectorPatches::object_slot, MotionVectorPatches::jitter_slot> bound_states;
   // Per-draw lookups kept for the next draw. Views and states (reset when the scene opens, they can be recreated between scenes):
   // the jitter path's last depth view and whether it's output sized (its depth test: "bound_states.DepthTested"); the motion
   // vector path's last accepted scene targets (the motion vector target is built for them) and the last blend state's opacity
   // (null = the default state, opaque) and masks. Shaders: the last vertex shader's patched version, the last pixel shader's of each
   // "PixelShaderPatch" (owned by "mv_vertex_shaders" / "mv_pixel_shaders", never erased), and the vertex shader's
   // "mv_bone_vertex_shaders" and "mv_resourceless_vertex_shaders" membership.
   ID3D11DepthStencilView* jitter_dsv = nullptr;
   bool jitter_dsv_scene_sized = false;
   ID3D11RenderTargetView* mv_accepted_rtv = nullptr;
   ID3D11DepthStencilView* mv_accepted_dsv = nullptr;
   ID3D11BlendState* mv_blend_state = nullptr;
   bool mv_blend_opaque = true;
   // See "ClassifyBoundBlend"
   bool mv_alpha_blended = false;
   std::optional<MotionVectorPatch::ReactiveMode> mv_reactive_mode;
   // The jitter path's last render target view and its resource (not referenced, only compared with "mv_scene_copy_dest")
   ID3D11RenderTargetView* jitter_rtv = nullptr;
   uint64_t jitter_rtv_resource = 0;
   uint32_t mv_last_vertex_shader_hash = 0;
   ID3D11VertexShader* mv_last_vertex_shader = nullptr;
   bool mv_last_vertex_shader_skinned = false;
   bool mv_last_vertex_shader_resourceless = false;
   struct LastPixelShader
   {
      uint32_t hash = 0;
      ID3D11PixelShader* shader = nullptr;
   };
   std::array<LastPixelShader, pixel_shader_patch_count> mv_last_pixel_shaders; // By "PixelShaderPatch"
   // The jitter buffer is still bound at PS "MotionVectorPatches::jitter_slot" (as "bound_states.jitter_bound" for the VS, reset by
   // "OnPushPixelConstantBuffers")
   bool ps_jitter_bound = false;
   PatchedDraws::BoundShader<ID3D11VertexShader> mv_bound_vertex_shader;
   PatchedDraws::BoundShader<ID3D11PixelShader> mv_bound_pixel_shader;
   // The patched vertex shaders that read vc3 (skinned), and those shown to read no resource (the others' second run needs them at
   // "MotionVectorPatches::previous_resources_slot"), by original hash
   std::unordered_set<uint32_t> mv_bone_vertex_shaders;
   std::unordered_set<uint32_t> mv_resourceless_vertex_shaders;
   // The bytes of vc2 / vc3 each patched vertex shader reads ("DXBC::ConstantBufferBytes": the previous frame's copies upload only
   // those), by original hash, and the last one's (see "mv_last_vertex_shader_hash")
   std::unordered_map<uint32_t, std::array<UINT, std::size(MotionVectorPatches::previous_slots)>> mv_vertex_shader_read_sizes;
   std::array<UINT, std::size(MotionVectorPatches::previous_slots)> mv_last_vertex_shader_read_sizes = {};

   // CPU copies of the vc2 / vc3 buffers the motion vector draws bind (one shared buffer each, mapped with discard every few draws;
   // draws in between reuse the last contents, see "PatchedDraws::ObjectConstants"). Every call but "MayBeRegistered" under
   // "mv_constants_mutex": a destroyed buffer's release can come from another thread.
   using ConstantsCopy = PatchedDraws::ObjectConstants::Copy;
   std::shared_mutex mv_constants_mutex;
   PatchedDraws::ObjectConstants mv_constants;
   std::vector<uint8_t> mv_camera_upload; // Scratch: an unmatched draw's vc2 with last frame's camera
   // Previous frame constants of the motion vector draws (see "PatchedDraws::PreviousConstants")
   PatchedDraws::PreviousConstants mv_previous_constants;
   // Motion vector draws by draw key (shaders, buffers, arguments), with objTM and vc2 / vc3. A draw takes the
   // previous frame's constants of its key's nearest draw (same object, a frame earlier).
   struct MotionVectorObject
   {
      PatchedDraws::ObjectTransform transform;
      ConstantsCopy object; // vc2
      ConstantsCopy bones;  // vc3, skinned draws only
   };
   PatchedDraws::FrameObjects<MotionVectorObject> mv_objects;
   // The frame's camera (vc2 projTM of its first draw) and the previous frame's
   std::array<float, 16> mv_camera = {};
   std::array<float, 16> mv_previous_camera = {};
   bool mv_camera_valid = false;
   bool mv_previous_camera_valid = false;
   uint32_t mv_frame_index = 0; // The Luma frame index of the last motion vector frame

   void ReleaseGTAOScratch()
   {
      gtao_depth_mips_texture.reset();
      for (auto& uav : gtao_depth_mip_uavs)
         uav.reset();
      gtao_depth_mips_srv.reset();
      for (auto& uav : gtao_working_uavs)
         uav.reset();
      for (auto& srv : gtao_working_srvs)
         srv.reset();
      gtao_final_texture.reset();
      gtao_final_uav.reset();
      gtao_knobs_cb.reset();
      gtao_width = 0;
      gtao_height = 0;
      gtao_format = DXGI_FORMAT_UNKNOWN;
   }

#if DEVELOPMENT
   com_ptr<ID3D11Buffer> bloom_blur_vc4_cb;
   com_ptr<ID3D11Buffer> bloom_downsample_vc4_cb;
   struct BloomConstantReadout
   {
      const char* name;
      com_ptr<ID3D11Buffer> SaintsRowTheThirdGameDeviceData::* source;
      UINT register_index;
      com_ptr<ID3D11Buffer> staging;
      float value[4];
   };
   BloomConstantReadout bloom_readouts[6] = {
      {"Source downsample Tint_color (vc4 c1)", &SaintsRowTheThirdGameDeviceData::bloom_source_downsample_vc4_cb, 1},
      {"Brightpass Bloom_curve_values (vc0 c26 / GooH c22)", &SaintsRowTheThirdGameDeviceData::bloom_brightpass_vc0_cb, g_gat_out_of_hell ? 22u : 26u},
      {"Brightpass Tint_color (vc4 c1)", &SaintsRowTheThirdGameDeviceData::bloom_brightpass_vc4_cb, 1},
      {"Blur Tint_color (vc4 c1)", &SaintsRowTheThirdGameDeviceData::bloom_blur_vc4_cb, 1},
      {"Downsample Tint_color (vc4 c1)", &SaintsRowTheThirdGameDeviceData::bloom_downsample_vc4_cb, 1},
      {"Combine Tint_color (vc4 c1)", &SaintsRowTheThirdGameDeviceData::bloom_combine_vc4_cb, 1},
   };

   com_ptr<ID3D11Buffer> ssao_vc0_cb;
   com_ptr<ID3D11Buffer> ssao_vc0_staging;
#endif
};

class SaintsRowTheThird final : public Game
{
   static SaintsRowTheThirdGameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<SaintsRowTheThirdGameDeviceData*>(device_data.game);
   }
   static const SaintsRowTheThirdGameDeviceData& GetGameDeviceData(const DeviceData& device_data)
   {
      return *static_cast<const SaintsRowTheThirdGameDeviceData*>(device_data.game);
   }

   // The blended forward draws write the reactive masks for FSR and Luma TAA (DLSS's current presets ignore them)
   static bool IsReactiveMaskUsed(const DeviceData& device_data)
   {
      return g_sr_reactive_enable && GetGameDeviceData(device_data).sr_active && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
   }

   static void OnMapBufferRegion(reshade::api::device* device, reshade::api::resource resource, uint64_t offset, uint64_t size, reshade::api::map_access access, void** data)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (device_data && device_data->game && GetGameDeviceData(*device_data).mv_active && access == reshade::api::map_access::write_discard && offset == 0 && data && *data)
      {
         auto& game_device_data = GetGameDeviceData(*device_data);
         // Lock free: the Map hooks see every Map of the game (vc0-vc4 are mapped with discard many times a frame, most of them other
         // buffers)
         if (!game_device_data.mv_constants.MayBeRegistered(resource.handle))
            return;
         const std::lock_guard lock(game_device_data.mv_constants_mutex);
         game_device_data.mv_constants.OnMap(resource.handle, offset, access, data);
      }
   }

   // Before a registered buffer's Unmap (the game has written it to the entry's "latest"): the write to the buffer. Not gated on
   // "mv_active": the present that turns it off can fall between the Map and its Unmap.
   static void OnUnmapBufferRegion(reshade::api::device* device, reshade::api::resource resource)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& game_device_data = GetGameDeviceData(*device_data);
      if (!game_device_data.mv_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(game_device_data.mv_constants_mutex);
      game_device_data.mv_constants.OnUnmap(resource.handle);
   }

   // Motion vectors: a destroyed registered buffer leaves the registry and the filter (its address can come back as another buffer, of
   // another size)
   static void OnDestroyResource(reshade::api::device* device, reshade::api::resource resource)
   {
      DeviceData* const device_data = device->get_private_data<DeviceData>();
      if (!device_data || !device_data->game)
         return;
      auto& game_device_data = GetGameDeviceData(*device_data);
      if (!game_device_data.mv_constants.MayBeRegistered(resource.handle))
         return;
      const std::lock_guard lock(game_device_data.mv_constants_mutex);
      game_device_data.mv_constants.Unregister(resource.handle);
   }

   // Motion vectors: the copy of the material target into the post scene (see "mv_scene_color")
   bool OverrideCopyResource(ID3D11Device* native_device, DeviceData& device_data, uint64_t& dst_resource, uint64_t& src_resource) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (game_device_data.mv_active && game_device_data.mv_scene_color_wanted)
      {
         game_device_data.mv_scene_copy_source = src_resource;
         game_device_data.mv_scene_copy_dest = dst_resource;
         game_device_data.mv_scene_copied |= src_resource == uint64_t(game_device_data.mv_scene_color.get());
      }
      return false;
   }
   bool OverrideCopyTextureRegion(ID3D11Device* native_device, DeviceData& device_data, uint64_t& dst_resource, uint32_t dst_subresource, const D3D11_BOX* dst_box, uint64_t& src_resource, uint32_t src_subresource, const D3D11_BOX* src_box) override
   {
      return OverrideCopyResource(native_device, device_data, dst_resource, src_resource);
   }

   // The bound shader's motion vector version (a pixel shader's: of "pixel_shader_patch"), patched from Core's bytecode copy on
   // first use (null if it can't be)
   template <typename T>
   static com_ptr<T> GetMotionVectorShader(ID3D11Device* native_device, DeviceData& device_data, uint32_t hash, reshade::api::pipeline pipeline, PixelShaderPatch pixel_shader_patch = PIXEL_SHADER_MOTION_VECTORS)
   {
      constexpr bool vertex = std::is_same_v<T, ID3D11VertexShader>;
      auto& game_device_data = GetGameDeviceData(device_data);
      auto& shaders = [&]() -> std::unordered_map<uint32_t, com_ptr<T>>&
      {
         if constexpr (vertex)
            return game_device_data.mv_vertex_shaders;
         else
            return game_device_data.mv_pixel_shaders[pixel_shader_patch];
      }();
      {
         const std::shared_lock lock(game_device_data.mv_mutex);
         if (const auto it = shaders.find(hash); it != shaders.end())
            return it->second;
      }
      const bool alpha_motion_vectors = !vertex && pixel_shader_patch == PIXEL_SHADER_ALPHA_MOTION_VECTORS;
      const bool mask = !vertex && pixel_shader_patch >= PIXEL_SHADER_MASK && !alpha_motion_vectors;
      const bool position_jitter = !vertex && pixel_shader_patch == PIXEL_SHADER_POSITION_JITTER;
      std::vector<uint8_t> patched;
      std::string error = "no bytecode";
      bool screen_space = false;
      // A sun shadow term without the NDC its position is rebuilt from: the game's shader goes on
      bool position_jitter_miss = false;
      {
         const std::shared_lock lock(s_mutex_generic);
         if (const auto it = device_data.pipeline_cache_by_pipeline_handle.find(pipeline.handle); it != device_data.pipeline_cache_by_pipeline_handle.end() && it->second->subobjects_cache)
         {
            const auto* desc = static_cast<const reshade::api::shader_desc*>(it->second->subobjects_cache[0].data);
            const auto* code = static_cast<const uint8_t*>(desc->code);
            if constexpr (vertex)
            {
               patched = MotionVectorPatch::PatchVertexShader(code, desc->code_size, MotionVectorPatches::layout, &error);
            }
            else if (position_jitter)
            {
               patched = MotionVectorPatches::PatchPositionJitterPixelShader(code, desc->code_size, &error, &position_jitter_miss);
            }
            else if (mask)
            {
               patched = MotionVectorPatch::PatchPixelShaderReactive(code, desc->code_size, MotionVectorPatches::layout, MotionVectorPatches::reactive_slot, MotionVectorPatch::ReactiveMode(pixel_shader_patch - PIXEL_SHADER_MASK), &error);
            }
            else if (alpha_motion_vectors)
            {
               patched = MotionVectorPatch::PatchPixelShaderReactive(code, desc->code_size, MotionVectorPatches::layout, UINT32_MAX, MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS, &error);
            }
            else
            {
               patched = MotionVectorPatch::PatchPixelShader(code, desc->code_size, MotionVectorPatches::layout, &error);
            }
            // Skinned: the bone palette vc3 ("Bone_weights") needs its own previous copy. Screen space quads (deferred lights, decals, 2D)
            // bind vc2 without placing vertices with its projTM: jittered, they'd shift against their own UVs and read the G-buffer off
            com_ptr<ID3D11ShaderReflection> reflection;
            if (vertex && !patched.empty() && Shader::d3d_reflect && SUCCEEDED(Shader::d3d_reflect(code, desc->code_size, IID_PPV_ARGS(&reflection))))
            {
               D3D11_SHADER_VARIABLE_DESC projection_desc;
               D3D11_SHADER_INPUT_BIND_DESC bind_desc;
               if (FAILED(reflection->GetVariableByName("projTM")->GetDesc(&projection_desc)) || (projection_desc.uFlags & D3D_SVF_USED) == 0)
               {
                  patched.clear();
                  error = "screen space (no vc2 projTM)";
                  screen_space = true;
               }
               else
               {
                  const bool skinned = SUCCEEDED(reflection->GetResourceBindingDescByName("vc3", &bind_desc)) && bind_desc.BindPoint == MotionVectorPatches::previous_slots[1].first;
                  D3D11_SHADER_DESC shader_desc;
                  bool resourceless = SUCCEEDED(reflection->GetDesc(&shader_desc));
                  for (UINT i = 0; resourceless && i < shader_desc.BoundResources; i++)
                     resourceless = SUCCEEDED(reflection->GetResourceBindingDesc(i, &bind_desc)) && (bind_desc.Type == D3D_SIT_CBUFFER || bind_desc.Type == D3D_SIT_SAMPLER);
                  std::array<UINT, std::size(MotionVectorPatches::previous_slots)> read_sizes;
                  for (size_t i = 0; i < read_sizes.size(); i++)
                     read_sizes[i] = DXBC::ConstantBufferBytes(code, desc->code_size, MotionVectorPatches::previous_slots[i].first);
                  const std::unique_lock lock(game_device_data.mv_mutex);
                  if (skinned)
                  {
                     game_device_data.mv_bone_vertex_shaders.insert(hash);
                  }
                  if (resourceless)
                  {
                     game_device_data.mv_resourceless_vertex_shaders.insert(hash);
                  }
                  game_device_data.mv_vertex_shader_read_sizes[hash] = read_sizes;
               }
            }
         }
      }
      com_ptr<T> shader;
      if (!patched.empty())
      {
         HRESULT hr = E_FAIL;
         if constexpr (vertex)
         {
            hr = native_device->CreateVertexShader(patched.data(), patched.size(), nullptr, &shader);
         }
         else
         {
            hr = native_device->CreatePixelShader(patched.data(), patched.size(), nullptr, &shader);
         }
         if (FAILED(hr))
         {
            error = std::format("create 0x{:08X}", uint32_t(hr));
         }
      }
      // Failures in every build (bug reports), every patched shader only in development
      if (!position_jitter_miss && (DEVELOPMENT || !shader))
      {
         const char* const kind = (vertex ? "VS" : (mask ? "PS mask" : (position_jitter ? "PS position jitter" : (alpha_motion_vectors ? "PS blended" : "PS"))));
         reshade::log::message((shader || screen_space) ? reshade::log::level::info : reshade::log::level::warning, std::format("[SR3 MV] {} 0x{:08X} {}", kind, hash, shader ? "patched" : error).c_str());
      }
      const std::unique_lock lock(game_device_data.mv_mutex);
      return shaders.try_emplace(hash, shader).first->second;
   }

   // The bound vertex shader's patched version (null if refused), looked up again only when the game's changes
   static ID3D11VertexShader* GetPatchedVertexShader(ID3D11Device* native_device, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t hash)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (hash != game_device_data.mv_last_vertex_shader_hash)
      {
         game_device_data.mv_last_vertex_shader = GetMotionVectorShader<ID3D11VertexShader>(native_device, device_data, hash, cmd_list_data.pipeline_state_original_vertex_shader).get();
         const std::shared_lock lock(game_device_data.mv_mutex);
         game_device_data.mv_last_vertex_shader_skinned = game_device_data.mv_bone_vertex_shaders.contains(hash);
         game_device_data.mv_last_vertex_shader_resourceless = game_device_data.mv_resourceless_vertex_shaders.contains(hash);
         const auto read_sizes = game_device_data.mv_vertex_shader_read_sizes.find(hash);
         game_device_data.mv_last_vertex_shader_read_sizes = (read_sizes != game_device_data.mv_vertex_shader_read_sizes.end() ? read_sizes->second : std::array<UINT, std::size(MotionVectorPatches::previous_slots)>{});
         game_device_data.mv_last_vertex_shader_hash = hash;
      }
      return game_device_data.mv_last_vertex_shader;
   }

   // The bound pixel shader's patched version of a kind, looked up again only when the game's changes (one per kind: the draws switch
   // between them)
   static ID3D11PixelShader* GetPatchedPixelShader(ID3D11Device* native_device, CommandListData& cmd_list_data, DeviceData& device_data, uint32_t hash, PixelShaderPatch pixel_shader_patch)
   {
      auto& last = GetGameDeviceData(device_data).mv_last_pixel_shaders[pixel_shader_patch];
      if (hash != last.hash)
      {
         last.shader = GetMotionVectorShader<ID3D11PixelShader>(native_device, device_data, hash, cmd_list_data.pipeline_state_original_pixel_shader, pixel_shader_patch).get();
         last.hash = hash;
      }
      return last.shader;
   }

   // The tracked bindings the "PatchedDraws::BoundStates" events update: the immediate context's
   static auto* GetBoundStates(reshade::api::command_list* cmd_list)
   {
      DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>();
      const CommandListData* const cmd_list_data = cmd_list->get_private_data<CommandListData>();
      return ((device_data && device_data->game && cmd_list_data && cmd_list_data->is_primary) ? &GetGameDeviceData(*device_data).bound_states : nullptr);
   }

   // The jitter buffer at VS "MotionVectorPatches::jitter_slot", bound once per scene (no game shader reads that slot, Luma's passes
   // put the game's bindings back; a game bind over it resets "jitter_bound", see "PatchedDraws::OnPushConstantBuffers"), or the same
   // at PS "MotionVectorPatches::jitter_slot" ("pixel"), for the patched pixel shaders that read it ("ps_jitter_bound")
   static void BindJitter(ID3D11DeviceContext* native_device_context, SaintsRowTheThirdGameDeviceData* game_device_data, bool pixel)
   {
      bool& jitter_bound = (pixel ? game_device_data->ps_jitter_bound : game_device_data->bound_states.jitter_bound);
      ID3D11Buffer* const jitter = game_device_data->mv_jitter_buffer.get();
      if (std::exchange(jitter_bound, true) && game_device_data->bound_states.tracking)
      {
         // The PS cache against the bound buffer, as "PatchedDraws::BoundStates::check" does for the tracked VS states
         if (pixel && game_device_data->bound_states.check)
         {
            com_ptr<ID3D11Buffer> bound_jitter;
            native_device_context->PSGetConstantBuffers(MotionVectorPatches::jitter_slot, 1, &bound_jitter);
            if (bound_jitter.get() != jitter)
            {
               game_device_data->bound_states.mismatches++;
            }
         }
         return;
      }
      if (pixel)
      {
         native_device_context->PSSetConstantBuffers(MotionVectorPatches::jitter_slot, 1, &jitter);
      }
      else
      {
         native_device_context->VSSetConstantBuffers(MotionVectorPatches::jitter_slot, 1, &jitter);
      }
   }
   // A game bind over PS "MotionVectorPatches::jitter_slot" ("ps_jitter_bound"), as "PatchedDraws::OnPushConstantBuffers" for the VS
   static void OnPushPixelConstantBuffers(reshade::api::command_list* cmd_list, reshade::api::shader_stage stages, reshade::api::pipeline_layout layout, uint32_t layout_param, const reshade::api::descriptor_table_update& update)
   {
      if ((stages & reshade::api::shader_stage::pixel) == 0 || update.type != reshade::api::descriptor_type::constant_buffer || MotionVectorPatches::jitter_slot < update.binding || MotionVectorPatches::jitter_slot >= update.binding + update.count)
         return;
      if (DeviceData* const device_data = cmd_list->get_device()->get_private_data<DeviceData>(); device_data && device_data->game)
      {
         GetGameDeviceData(*device_data).ps_jitter_bound = false;
      }
   }

   // A sun shadow term ("position_jitter_pixel_shaders") with its patched pixel shader and the jitter buffer at PS
   // "MotionVectorPatches::jitter_slot", left bound like the motion vector shaders (with the game's VS: a full screen quad). False if
   // its shader can't be patched (the draw runs untouched).
   static bool DrawWithPositionJitter(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (!game_device_data.mv_jitter_buffer)
         return false;
      ID3D11PixelShader* const pixel_shader = GetPatchedPixelShader(native_device, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], PIXEL_SHADER_POSITION_JITTER);
      if (!pixel_shader)
         return false;
      PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv_bound_vertex_shader);
      PatchedDraws::BindPatchedShader(native_device_context, pixel_shader, &game_device_data.mv_bound_pixel_shader);
      BindJitter(native_device_context, &game_device_data, true);
      draw();
      return true;
   }

   // Classifies the bound blend state (cached in "mv_blend_state"): "mv_blend_opaque" for the motion vectors (translucent draws keep the
   // motion vectors of what's behind them, and so do draws that write no color: every blend state writes the motion vector target, see
   // "OnCreateBlendState"; the material pass blends One/Zero, an opaque write), and "mv_reactive_mode" for the masks: none (opaque,
   // the god rays' ONE / ONE, DEST_COLOR, no color written), ALPHA (SRC_ALPHA / INV_SRC_ALPHA; reactive and transparency &
   // composition), ADDITIVE (SRC_ALPHA / ONE: the coronas' depth tested quad; reactive), PREMULTIPLIED (ONE / INV_SRC_ALPHA: most
   // particles, whose glows go additive with alpha 0, e.g. PS 0xB27F5205; reactive from the color too). "mv_alpha_blended": exactly the
   // states whose motion vector target "OnCreateBlendState" blends ("blend_alpha_blended_target")
   static void ClassifyBoundBlend(ID3D11DeviceContext* native_device_context, SaintsRowTheThirdGameDeviceData* game_device_data)
   {
      ID3D11BlendState* const blend_state = game_device_data->bound_states.BlendState(native_device_context);
      if (blend_state == game_device_data->mv_blend_state)
         return;
      D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
      if (blend_state)
      {
         blend_state->GetDesc(&blend_desc);
      }
      const D3D11_RENDER_TARGET_BLEND_DESC& rt0_blend = blend_desc.RenderTarget[0];
      game_device_data->mv_blend_opaque = rt0_blend.RenderTargetWriteMask != 0 && (!rt0_blend.BlendEnable || (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_ZERO && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD));
      game_device_data->mv_alpha_blended = rt0_blend.BlendEnable && rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD;
      game_device_data->mv_reactive_mode.reset();
      if (rt0_blend.RenderTargetWriteMask != 0 && rt0_blend.BlendEnable && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD)
      {
         if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
         {
            game_device_data->mv_reactive_mode = MotionVectorPatch::ReactiveMode::ALPHA;
         }
         else if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_ONE)
         {
            game_device_data->mv_reactive_mode = MotionVectorPatch::ReactiveMode::ADDITIVE;
         }
         else if (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
         {
            game_device_data->mv_reactive_mode = MotionVectorPatch::ReactiveMode::PREMULTIPLIED;
         }
      }
      game_device_data->mv_blend_state = blend_state;
   }

   // The camera motion fill (see "Luma_SR3_MotionVectorFill.hlsl") of the motion vector texels no patched draw wrote and, with
   // "write_masks", FSR's and Luma TAA's masks from what the blended forward draws wrote. The bound state is kept.
   static void DispatchMotionVectorFill(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, bool write_masks)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // Current clip space to the previous frame's: previous projTM * inverse(current), in double (absolute world translation)
      Math::Matrix44D current, previous;
      current.SetIdentity();
      previous.SetIdentity();
      if (game_device_data.mv_camera_valid && game_device_data.mv_previous_camera_valid)
      {
         for (int i = 0; i < 16; i++)
         {
            current.GetData()[i] = game_device_data.mv_camera[i];
            previous.GetData()[i] = game_device_data.mv_previous_camera[i];
         }
         current.Invert();
      }
      const Math::Matrix44D reprojection = previous * current;
      // The reactive and transparency & composition masks, written by the fill from what the blended forward draws wrote (with
      // "write_masks": at the first post pass, all drawn by now)
      const auto& masks = game_device_data.mv_reactive;
      const bool write_reactive = write_masks && IsReactiveMaskUsed(device_data) && masks.target.srv && masks.reactive.uav && masks.transparency.uav;
      float constants[24] = {};
      for (int i = 0; i < 16; i++)
         constants[i] = float(reprojection.GetData()[i]);
      constants[16] = game_device_data.mv_jitter_ndc[0];
      constants[17] = game_device_data.mv_jitter_ndc[1];
      constants[18] = float(game_device_data.mv_render_size[0]);
      constants[19] = float(game_device_data.mv_render_size[1]);
      constants[20] = g_sr_reactive_scale;
      constants[21] = g_sr_reactive_threshold;
      constants[22] = (write_reactive ? 1.f : 0.f);
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      // ponytail: a shader reload between the frame start and here (DEV) leaves the fill's marker for a frame
      if (HasShaders(device_data.native_compute_shaders, "SR3 Motion Vector Fill CS"_h) && PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(game_device_data.mv_fill_buffer), constants, sizeof(constants)))
      {
         DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         graphics_state.Cache(native_device_context, device_data.uav_max_count);
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         // The depth may be bound as the depth target, and the motion vectors and masks as render targets
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
         ID3D11Buffer* const buffer = game_device_data.mv_fill_buffer.get();
         ID3D11ShaderResourceView* const srvs[2] = {game_device_data.mv_frame_depth.get(), (write_reactive ? masks.target.srv.get() : nullptr)};
         ID3D11UnorderedAccessView* const uavs[3] = {game_device_data.mv.uav.get(), (write_reactive ? masks.reactive.uav.get() : nullptr), (write_reactive ? masks.transparency.uav.get() : nullptr)};
         native_device_context->CSSetConstantBuffers(0, 1, &buffer);
         native_device_context->CSSetShaderResources(0, UINT(std::size(srvs)), srvs);
         native_device_context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
         native_device_context->CSSetShader(device_data.native_compute_shaders.at("SR3 Motion Vector Fill CS"_h).get(), nullptr, 0);
         native_device_context->Dispatch((game_device_data.mv_render_size[0] + 7) / 8, (game_device_data.mv_render_size[1] + 7) / 8, 1);
         compute_state.Restore(native_device_context);
         graphics_state.Restore(native_device_context);
         game_device_data.mv_fill_frame = cb_luma_global_settings.FrameIndex;
#if DEVELOPMENT
         g_frame_counts_this_frame.mv_fills++;
#endif
         if (write_reactive)
         {
            game_device_data.mv_reactive_written = true;
            game_device_data.sr_reactive_frame = cb_luma_global_settings.FrameIndex;
         }
      }
   }

   // Draws an opaque main material pass draw (the fp16 scene alone, output sized, with depth) with the patched shaders, adding the
   // motion vector target ("target_slot", past the game's) and the previous frame's vc2 / vc3 ("previous_slots"). False if it can't
   // (the draw then goes to "DrawWithJitter").
   // "blended": an alpha blended forward draw "DrawWithJitter" found in the post scene. Its motion vector is blended by its alpha (the
   // alpha blending states blend the motion vector target too, see "OnCreateBlendState"; Core's "ALPHA_MOTION_VECTORS", as Dead Space's),
   // so its opaque texels (a fading car) move with it and its empty ones keep what's behind. False if it can't: the mask instead.
   static bool DrawWithMotionVectors(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv, bool blended = false)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // The G-buffer (2-3 targets, output sized depth) opens the scene; post passes with 2 targets must not reopen it
      if (rtvs[0] && rtvs[1])
      {
         if (!game_device_data.mv_scene_open && dsv)
         {
            uint4 gbuffer_depth_size;
            DXGI_FORMAT unused_gbuffer_format;
            GetResourceInfo(dsv, gbuffer_depth_size, unused_gbuffer_format);
            if (gbuffer_depth_size.x == device_data.output_resolution.x && gbuffer_depth_size.y == device_data.output_resolution.y)
            {
               game_device_data.mv_scene_open = true;
               game_device_data.mv_scene_copied = false;
               game_device_data.mv_scene_copy_source = 0;
               game_device_data.mv_scene_copy_dest = 0;
               game_device_data.jitter_dsv = nullptr;
               game_device_data.bound_states.ResetDepthTest();
               // The jitter buffer is rewritten (or recreated) below
               game_device_data.bound_states.jitter_bound = false;
               game_device_data.ps_jitter_bound = false;
               game_device_data.mv_accepted_rtv = nullptr;
               game_device_data.mv_accepted_dsv = nullptr;
               game_device_data.mv_blend_state = nullptr;
               game_device_data.mv_blend_opaque = true;
               game_device_data.mv_alpha_blended = false;
               game_device_data.mv_reactive_mode.reset();
               game_device_data.jitter_rtv = nullptr;
               game_device_data.jitter_rtv_resource = 0;
               game_device_data.mv_reactive_written = false;
               // Halton (2, 3) over the upscaler's phase count; pixels to NDC (y up). None until the upscaler is ready and drew the last
               // frame (see "sr_temporal"): while the SR bridge's helper starts, the scene stays unjittered and SMAA antialiases it. The
               // readiness is checked here, not at present: the selection can change between the two.
               const SR::InstanceData* sr_instance_data = (game_device_data.sr_active ? device_data.GetSRInstanceData() : nullptr);
               if (sr_instance_data && !sr_implementations[device_data.sr_type]->IsReady(sr_instance_data))
               {
                  sr_instance_data = nullptr;
               }
               const bool sr_jitter = ((sr_instance_data && game_device_data.sr_temporal) || g_mv_force_jitter) && !g_mv_disable_jitter;
               game_device_data.mv_jitter = (sr_jitter ? GetSRJitter(device_data, sr_instance_data) : std::array<float, 2>{});
               // SMAA T2x: the sample offsets (0.25, 0.25) then (-0.25, -0.25) in y down pixels, for "SMAA.hlsl"'s T2x subsample indices 1
               // and 2 (its table read with y up, as BL GOTY). The projection moves the other way. Only right after a T2x frame: the first
               // one, or one after a gap, is unjittered and seeds the history.
               game_device_data.t2x_phase = ((game_device_data.t2x_active && !g_mv_disable_jitter && game_device_data.t2x_frames[0].texture && game_device_data.t2x_frame + 1 == cb_luma_global_settings.FrameIndex) ? int(cb_luma_global_settings.FrameIndex & 1) : -1);
               if (game_device_data.t2x_phase >= 0)
               {
                  const float shift = (game_device_data.t2x_phase == 0 ? -0.25f : 0.25f);
                  game_device_data.mv_jitter = {shift, shift};
               }
               game_device_data.mv_jitter_ndc = {game_device_data.mv_jitter[0] * 2.f / float(gbuffer_depth_size.x), game_device_data.mv_jitter[1] * -2.f / float(gbuffer_depth_size.y)};
               const float ndc_jitter[4] = {game_device_data.mv_jitter_ndc[0], game_device_data.mv_jitter_ndc[1], 0.f, 0.f};
               game_device_data.mv_render_size = {uint32_t(gbuffer_depth_size.x), uint32_t(gbuffer_depth_size.y)};
               if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(game_device_data.mv_jitter_buffer), ndc_jitter, sizeof(ndc_jitter)))
               {
                  // No stale jitter on the material draws either: no motion vectors this frame
                  game_device_data.mv_jitter = {};
                  game_device_data.mv_jitter_ndc = {};
                  game_device_data.mv_jitter_buffer.reset();
                  game_device_data.t2x_phase = -1;
               }
            }
         }
         game_device_data.mv_scene_color_wanted |= game_device_data.mv_scene_open;
         return false;
      }
      // The scene target alone, plus the motion vector and mask targets the last draws left bound
      for (UINT slot = 1; slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
      {
         if (rtvs[slot] && (slot != MotionVectorPatches::target_slot || rtvs[slot] != game_device_data.mv.rtv) && (slot != MotionVectorPatches::reactive_slot || rtvs[slot] != game_device_data.mv_reactive.target.rtv))
            return false;
      }
      if (!rtvs[0] || !dsv || !game_device_data.mv_scene_open)
         return false;
      // Known targets: checked, and the motion vector target built for them. An alpha blended draw goes into the post scene, the
      // material target's copy ("DrawWithJitter" checked it): the motion vector target is built and the frame started by then.
      if (blended)
      {
         if (!game_device_data.mv.rtv || game_device_data.mv_frame_ended)
            return false;
      }
      else if (rtvs[0].get() != game_device_data.mv_accepted_rtv || dsv != game_device_data.mv_accepted_dsv)
      {
         com_ptr<ID3D11Resource> color;
         rtvs[0]->GetResource(&color);
         if (!color || color != game_device_data.mv_scene_color)
            return false;
         D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
         rtvs[0]->GetDesc(&rtv_desc);
         // The motion vector target is single sampled; an MSAA scene (display.ini MSAA_Level) turns the upscaler off (see "sr_active")
         if (rtv_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT || rtv_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D)
            return false;
         uint4 size, depth_size;
         DXGI_FORMAT unused_format;
         GetResourceInfo(rtvs[0].get(), size, unused_format);
         GetResourceInfo(dsv, depth_size, unused_format);
         // The main scene only (reflections and cube faces are smaller)
         if (size.x != device_data.output_resolution.x || size.y != device_data.output_resolution.y || depth_size.x != size.x || depth_size.y != size.y)
            return false;
         const std::unique_lock lock(game_device_data.mv_mutex);
         D3D11_TEXTURE2D_DESC desc = {};
         if (game_device_data.mv.texture)
         {
            game_device_data.mv.texture->GetDesc(&desc);
         }
         // R16G16_FLOAT: the patched draws' motion is analytic, and float16 keeps it within 0.05 % at half the bandwidth (the draws, the
         // fill, the upscaler). Shared with the SR bridge's helper (see "SRBridge::CreateSharableTexture").
         const DXGI_FORMAT mv_format = (g_mv_half_float ? DXGI_FORMAT_R16G16_FLOAT : DXGI_FORMAT_R32G32_FLOAT);
         if (desc.Width != size.x || desc.Height != size.y || desc.Format != mv_format)
         {
            game_device_data.mv = {};
            game_device_data.mv_reactive = {};
            // The fill reads the target back through its UAV
            D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support = {mv_format};
            const bool typed_uav_load = SUCCEEDED(native_device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))) && (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
            desc = {.Width = size.x, .Height = size.y, .MipLevels = 1, .ArraySize = 1, .Format = mv_format, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | (typed_uav_load ? D3D11_BIND_UNORDERED_ACCESS : 0u)};
            if (FAILED(SRBridge::CreateSharableTexture(native_device, desc, &game_device_data.mv.texture)) || FAILED(native_device->CreateRenderTargetView(game_device_data.mv.texture.get(), nullptr, &game_device_data.mv.rtv)))
            {
               game_device_data.mv = {};
               return false;
            }
            if (typed_uav_load)
            {
               native_device->CreateUnorderedAccessView(game_device_data.mv.texture.get(), nullptr, &game_device_data.mv.uav);
            }
            native_device->CreateShaderResourceView(game_device_data.mv.texture.get(), nullptr, &game_device_data.mv.srv);
            game_device_data.mv_frame_ended = true;
         }
         game_device_data.mv_accepted_rtv = rtvs[0].get();
         game_device_data.mv_accepted_dsv = dsv;
      }
      ClassifyBoundBlend(native_device_context, &game_device_data);
      if (!game_device_data.mv_blend_opaque && !blended)
         return false;

      ID3D11VertexShader* const vertex_shader = GetPatchedVertexShader(native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]);
      ID3D11PixelShader* pixel_shader = GetPatchedPixelShader(native_device, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], (blended ? PIXEL_SHADER_ALPHA_MOTION_VECTORS : PIXEL_SHADER_MOTION_VECTORS));
      if (!vertex_shader || !pixel_shader || !game_device_data.mv_jitter_buffer)
         return false;
      if (std::exchange(game_device_data.mv_frame_ended, false))
      {
         // The material draws bind the G-buffer depth (IR_GBuffer_Depth) at PS t14
         game_device_data.mv_frame_depth.reset();
         native_device_context->PSGetShaderResources(14, 1, &game_device_data.mv_frame_depth);
         if (game_device_data.mv_frame_depth)
         {
            D3D11_SHADER_RESOURCE_VIEW_DESC depth_desc;
            game_device_data.mv_frame_depth->GetDesc(&depth_desc);
            uint4 frame_depth_size;
            DXGI_FORMAT unused_depth_format;
            GetResourceInfo(game_device_data.mv_frame_depth.get(), frame_depth_size, unused_depth_format);
            if (depth_desc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS || depth_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || frame_depth_size.x != device_data.output_resolution.x || frame_depth_size.y != device_data.output_resolution.y)
            {
               game_device_data.mv_frame_depth.reset();
            }
         }
         {
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            game_device_data.mv_fill_pending = game_device_data.mv_frame_depth && game_device_data.mv.uav && HasShaders(device_data.native_compute_shaders, "SR3 Motion Vector Fill CS"_h);
         }
         game_device_data.mv_markers_filled = false;
         // The fill's marker: the largest float16, exact in both formats (see "Luma_SR3_MotionVectorFill.hlsl")
         const FLOAT clear_value = (game_device_data.mv_fill_pending ? 65504.f : 0.f);
         const FLOAT clear[4] = {clear_value, clear_value, 0.f, 0.f};
         native_device_context->ClearRenderTargetView(game_device_data.mv.rtv.get(), clear);
         // The masks: what the blended forward draws write, from zero
         const bool reactive_mask_used = IsReactiveMaskUsed(device_data);
         auto& masks = game_device_data.mv_reactive;
         if (reactive_mask_used && (!masks.target.texture || !masks.reactive.uav || !masks.transparency.uav))
         {
            D3D11_TEXTURE2D_DESC mv_desc = {};
            game_device_data.mv.texture->GetDesc(&mv_desc);
            const D3D11_TEXTURE2D_DESC target_desc = {.Width = mv_desc.Width, .Height = mv_desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8_UNORM, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE};
            const D3D11_TEXTURE2D_DESC mask_desc = {.Width = mv_desc.Width, .Height = mv_desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8_UNORM, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
            const std::unique_lock lock(game_device_data.mv_mutex);
            masks = {};
            if (SUCCEEDED(native_device->CreateTexture2D(&target_desc, nullptr, &masks.target.texture)) && SUCCEEDED(native_device->CreateRenderTargetView(masks.target.texture.get(), nullptr, &masks.target.rtv)))
            {
               native_device->CreateShaderResourceView(masks.target.texture.get(), nullptr, &masks.target.srv);
            }
            if (SUCCEEDED(SRBridge::CreateSharableTexture(native_device, mask_desc, &masks.reactive.texture)))
            {
               native_device->CreateUnorderedAccessView(masks.reactive.texture.get(), nullptr, &masks.reactive.uav);
            }
            if (SUCCEEDED(SRBridge::CreateSharableTexture(native_device, mask_desc, &masks.transparency.texture)))
            {
               native_device->CreateUnorderedAccessView(masks.transparency.texture.get(), nullptr, &masks.transparency.uav);
            }
            game_device_data.sr_reactive_frame = cb_luma_global_settings.FrameIndex;
         }
         // Read only while the masks are used (the mask draws and the fill check it too)
         if (reactive_mask_used && masks.target.rtv)
         {
            const FLOAT zero[4] = {};
            native_device_context->ClearRenderTargetView(masks.target.rtv.get(), zero);
         }
         // Last frame's camera and objects are the previous ones, unless frames without a scene (menus, videos) came between
         game_device_data.mv_previous_camera = game_device_data.mv_camera;
         game_device_data.mv_previous_camera_valid = game_device_data.mv_camera_valid && cb_luma_global_settings.FrameIndex - game_device_data.mv_frame_index <= 1;
         game_device_data.mv_camera_valid = false;
         game_device_data.mv_frame_index = cb_luma_global_settings.FrameIndex;
#if DEVELOPMENT
         g_mv_tiebreak_collisions_last_frame = PatchedDraws::CountTieBreakCollisions(game_device_data.mv_objects.Current(), [](const auto& a, const auto& b)
            { return PatchedDraws::SameBytes(a.object, b.object) && PatchedDraws::SameBytes(a.bones, b.bones); });
#endif
         game_device_data.mv_objects.EndFrame(game_device_data.mv_previous_camera_valid);
      }

      // The game's vc2 / vc3, vc3 only for the skinned vertex shaders (the others declare none, their second run reads nothing at its
      // previous slot). The slots added past them stay bound after the draw: no game shader reads a constant buffer at slot 9 or above.
      static_assert(MotionVectorPatches::previous_slots[0].first == MotionVectorPatches::object_slot && MotionVectorPatches::previous_slots[1].first == MotionVectorPatches::object_slot + 1);
      ID3D11Buffer* const object_buffer = game_device_data.bound_states.ObjectBuffer(native_device_context);
      const bool skinned = game_device_data.mv_last_vertex_shader_skinned;
      com_ptr<ID3D11Buffer> bones_buffer;
      if (skinned)
      {
         native_device_context->VSGetConstantBuffers(MotionVectorPatches::previous_slots[1].first, 1, &bones_buffer);
      }
      const bool resourceless = game_device_data.mv_last_vertex_shader_resourceless;
      // Their CPU copies (null until their first Unmap), registered for a copy at every Unmap; both under one lock
      SaintsRowTheThirdGameDeviceData::ConstantsCopy object;
      SaintsRowTheThirdGameDeviceData::ConstantsCopy bones;
      {
         const std::lock_guard lock(game_device_data.mv_constants_mutex);
         const auto snapshot = [&](ID3D11Buffer* buffer) -> SaintsRowTheThirdGameDeviceData::ConstantsCopy
         { return buffer ? game_device_data.mv_constants.Snapshot(game_device_data.mv_constants.Register(buffer)) : nullptr; };
         object = snapshot(object_buffer);
         if (skinned)
         {
            bones = snapshot(bones_buffer.get());
         }
      }
      const auto copy_size = [](const SaintsRowTheThirdGameDeviceData::ConstantsCopy& copy)
      { return copy ? copy->size() : size_t(0); };
      // The previous frame's vc2 / vc3: the same object's from last frame, else this draw's with last frame's camera (no object motion).
      // None (no CPU copy yet): the current ones (zero motion).
      const std::vector<uint8_t>* uploads[std::size(MotionVectorPatches::previous_slots)] = {};
      // vc2: projTM c0-c3 (the camera), objTM c16-c18 (translation in .w)
      constexpr size_t camera_size = sizeof(game_device_data.mv_camera);
      const SaintsRowTheThirdGameDeviceData::MotionVectorObject* match = nullptr; // Last frame's same object, see "FindNearest" below
      if (copy_size(object) >= 19 * 16 && (!skinned || copy_size(bones) != 0))
      {
         if (!game_device_data.mv_camera_valid)
         {
            // The camera needs a perspective (clip w, row 3, depends on position): a screen space draw's identity or orthographic projTM
            // would feed the camera fill and FSR a wrong camera (as in Mass Effect LE, see "DLAA-From-Scratch-Lessons.md", "The world
            // camera needs a perspective")
            const auto* const projection = reinterpret_cast<const float*>(object->data());
            if (std::abs(projection[12]) + std::abs(projection[13]) + std::abs(projection[14]) >= 0.5f)
            {
               std::memcpy(game_device_data.mv_camera.data(), object->data(), camera_size);
               game_device_data.mv_camera_valid = true;
            }
#if DEVELOPMENT
            else
            {
               g_frame_counts_this_frame.mv_flat_cameras++;
            }
#endif
         }
         // Draw key: same mesh, same shaders. Objects sharing it (props) are told apart by objTM. No instance count: frustum culling
         // changes it for the instanced statics as the camera turns.
         UINT vertex_offset = 0;
         ID3D11Buffer* const vertex_buffer = game_device_data.bound_states.VertexBuffer(native_device_context, &vertex_offset);
         UINT index_offset = 0;
         ID3D11Buffer* const index_buffer = game_device_data.bound_states.IndexBuffer(native_device_context, &index_offset);
#if DEVELOPMENT
         if (game_device_data.bound_states.check && game_device_data.bound_states.tracked && (vertex_offset != game_device_data.bound_states.vertex_offset || index_offset != game_device_data.bound_states.index_offset))
         {
            game_device_data.bound_states.mismatches++;
         }
#endif
         const DrawDispatchData& draw_data = last_draw_dispatch_data;
         uint64_t key = 0;
         for (const uint64_t value : {uint64_t(original_shader_hashes.vertex_shaders[0]), uint64_t(original_shader_hashes.pixel_shaders[0]), reinterpret_cast<uint64_t>(vertex_buffer), uint64_t(vertex_offset), reinterpret_cast<uint64_t>(index_buffer), uint64_t(index_offset), uint64_t(draw_data.index_count), uint64_t(draw_data.first_index), uint64_t(uint32_t(draw_data.vertex_offset)), uint64_t(draw_data.vertex_count), uint64_t(draw_data.first_vertex)})
         {
            HashCombine(key, value);
         }
         // objTM: vc2 rows 16-18 (3x4, column vectors)
         PatchedDraws::ObjectTransform transform;
         std::memcpy(transform.data(), object->data() + 16 * 16, sizeof(transform));

         // The same object at the same transform by its draw order or the exact index, else a linear search among the key's candidates
         match = game_device_data.mv_objects.FindNearest(key, transform, [&](const auto& candidate)
            { return copy_size(candidate.object) == object->size() && copy_size(candidate.bones) == copy_size(bones); });
         // Draws with another projTM than the frame's camera (sky, windows at infinity) are left as is and not tracked
         const bool tracked = match || std::memcmp(object->data(), game_device_data.mv_camera.data(), camera_size) == 0;
         if (match)
         {
            // Last frame's list outlives the draw (the previous objects only change at the next frame start)
            uploads[0] = match->object.get();
            if (skinned)
            {
               uploads[1] = match->bones.get();
            }
         }
         // Not found: its own constants with last frame's camera (camera motion only)
         else if (tracked && game_device_data.mv_previous_camera_valid)
         {
            auto& upload = game_device_data.mv_camera_upload;
            upload.assign(object->begin(), object->end());
            std::memcpy(upload.data(), game_device_data.mv_previous_camera.data(), camera_size);
            uploads[0] = &upload;
         }
         if (tracked)
         {
            // Kept as drawn for the next frame
            game_device_data.mv_objects.Push(key, {transform, object, bones});
         }
      }
      // An alpha blended draw without a previous position (no constants copy yet, or drawn with another camera) has no motion of its own
      // to blend: the mask instead ("DrawWithJitter")
      if (blended && !uploads[0])
         return false;
      // An unmatched one (its own constants with last frame's camera: the camera motion only) also writes FSR's and Luma TAA's mask, as
      // its motion vectors miss its own motion (AMD's FSR manual; Dead Space's unmatched particles). Matched ones move right, unmasked.
      ID3D11RenderTargetView* mask_rtv = nullptr;
      if (blended && !match && IsReactiveMaskUsed(device_data) && game_device_data.mv_reactive.target.rtv)
      {
         if (ID3D11PixelShader* const mask_shader = GetPatchedPixelShader(native_device, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], PixelShaderPatch(PIXEL_SHADER_MASK + uint8_t(MotionVectorPatch::ReactiveMode::ALPHA_MOTION_VECTORS))))
         {
            pixel_shader = mask_shader;
            mask_rtv = game_device_data.mv_reactive.target.rtv.get();
         }
      }
      // An alpha blended draw blends its motion vector with what's under it: texels no opaque motion vector draw wrote still hold the
      // fill's marker (65504), which the blend would turn into a huge motion. The fill gives them their camera motion first.
      if (blended && game_device_data.mv_fill_pending && !std::exchange(game_device_data.mv_markers_filled, true))
      {
         DispatchMotionVectorFill(native_device, native_device_context, device_data, false);
      }
      ID3D11Buffer* const current[] = {object_buffer, bones_buffer.get()};
      const std::span<const UINT> read_sizes = (g_mv_read_sizes ? std::span<const UINT>(game_device_data.mv_last_vertex_shader_read_sizes) : std::span<const UINT>());
      game_device_data.mv_previous_constants.Bind(native_device, native_device_context, MotionVectorPatches::previous_slots, uploads, current, "SR3", read_sizes);
      BindJitter(native_device_context, &game_device_data, false);
      // The second run's resources: the current ones (no copies kept, see "MotionVectorPatches::previous_resources_slot")
      if (!resourceless)
      {
         com_ptr<ID3D11ShaderResourceView> resources[MotionVectorPatches::resource_slots];
         native_device_context->VSGetShaderResources(0, MotionVectorPatches::resource_slots, &resources[0]);
         ID3D11ShaderResourceView* previous_resources[MotionVectorPatches::resource_slots] = {};
         for (UINT slot = 0; slot < MotionVectorPatches::resource_slots; slot++)
            previous_resources[slot] = resources[slot].get();
         native_device_context->VSSetShaderResources(MotionVectorPatches::previous_resources_slot, MotionVectorPatches::resource_slots, previous_resources);
      }
      // Left bound after the draw (set directly, bypassing Core's state tracking): the game's next draws either bind their own
      // targets and shaders, or are motion vector draws too. The draws in between write no "o4" (no game pixel shader declares a
      // fifth target), so the motion vector target keeps its contents. A mask target a blended draw left bound goes (the mask draws
      // bind no motion vector target). An alpha blended draw binds its mask target too, and unbinds both after the draw.
      if (blended || rtvs[MotionVectorPatches::target_slot] != game_device_data.mv.rtv)
      {
         ID3D11RenderTargetView* targets[MotionVectorPatches::reactive_slot + 1] = {rtvs[0].get()};
         targets[MotionVectorPatches::target_slot] = game_device_data.mv.rtv.get();
         targets[MotionVectorPatches::reactive_slot] = mask_rtv;
         native_device_context->OMSetRenderTargets((mask_rtv ? MotionVectorPatches::reactive_slot : MotionVectorPatches::target_slot) + 1, targets, dsv);
      }
      PatchedDraws::BindPatchedShader(native_device_context, vertex_shader, &game_device_data.mv_bound_vertex_shader);
      PatchedDraws::BindPatchedShader(native_device_context, pixel_shader, &game_device_data.mv_bound_pixel_shader);

      draw();

      if (!resourceless)
      {
         ID3D11ShaderResourceView* const null_resources[MotionVectorPatches::resource_slots] = {};
         native_device_context->VSSetShaderResources(MotionVectorPatches::previous_resources_slot, MotionVectorPatches::resource_slots, null_resources);
      }
      if (blended)
      {
         // The game's next blended draws may not write them (see "UnbindUnwrittenTargets")
         ID3D11RenderTargetView* const scene_target = rtvs[0].get();
         native_device_context->OMSetRenderTargets(1, &scene_target, dsv);
#if DEVELOPMENT
         g_frame_counts_this_frame.alpha_mv_draws++;
         g_frame_counts_this_frame.reactive_draws += mask_rtv != nullptr;
#endif
      }
      return true;
   }

   // The upscaler on the jittered scene (the post scene, see "ResolveScene"), the G-buffer depth and the motion vectors; the result goes
   // back into the scene. False if it didn't draw (missing input, or the upscaler failed). The SR bridge's helper reads the textures made
   // here as they are (see "SRBridge::CreateSharableTexture"), the game's through copies.
   static bool DrawUpscaler(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, ID3D11Texture2D* scene, const D3D11_TEXTURE2D_DESC& scene_desc, ID3D11Resource* depth, uint32_t render_width, uint32_t render_height)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (!game_device_data.mv.texture || !game_device_data.mv_camera_valid)
         return false;
      D3D11_TEXTURE2D_DESC mv_desc;
      game_device_data.mv.texture->GetDesc(&mv_desc);
      if (scene_desc.Width != mv_desc.Width || scene_desc.Height != mv_desc.Height)
         return false;
      // None when "Super Resolution" changed after present (see "sr_active"): no output texture is made for it
      SR::InstanceData* const sr_instance_data = device_data.GetSRInstanceData();
      if (!sr_instance_data)
         return false;

      // A missing output or a failed draw: back to SMAA until the upscaler is picked again
      const auto fail = [&]()
      {
         device_data.sr_suppressed = true;
#if DEVELOPMENT
         g_frame_counts_this_frame.sr_failures++;
#endif
         return false;
      };

      D3D11_TEXTURE2D_DESC output_desc = {};
      if (device_data.sr_output_color)
      {
         device_data.sr_output_color->GetDesc(&output_desc);
      }
      if (output_desc.Width != scene_desc.Width || output_desc.Height != scene_desc.Height)
      {
         device_data.sr_output_color.reset();
         output_desc = {.Width = scene_desc.Width, .Height = scene_desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
         SRBridge::CreateSharableTexture(native_device, output_desc, &device_data.sr_output_color);
         game_device_data.sr_output_recreated = true;
      }
      if (!device_data.sr_output_color)
         return fail();

      // FSR needs the camera (DLSS ignores it): projTM (vc2 c0-c3) is a column vector view projection with absolute world translation,
      // finite (A ~= 1.00001 at near 0.15: far ~15 km)
      const SR::ViewProjectionCamera camera = SR::GetViewProjectionCamera(game_device_data.mv_camera.data(), /*row_vectors*/ false);

      SR::SettingsData settings_data;
      settings_data.output_width = scene_desc.Width;
      settings_data.output_height = scene_desc.Height;
      settings_data.render_width = render_width;
      settings_data.render_height = render_height;
      settings_data.dynamic_resolution = false;
      settings_data.hdr = true;
      settings_data.inverted_depth = false;
      settings_data.mvs_jittered = false;
      // The motion vectors are UV deltas of the rendered area (the viewport), previous minus current
      settings_data.mvs_x_scale = float(render_width);
      settings_data.mvs_y_scale = float(render_height);
      settings_data.auto_exposure = (device_data.sr_type != SR::Type::FSR);
      settings_data.render_preset = dlss_render_preset;
      sr_implementations[device_data.sr_type]->UpdateSettings(sr_instance_data, native_device_context, settings_data);

      SR::SuperResolutionImpl::DrawData draw_data;
      draw_data.source_color = scene;
      draw_data.output_color = device_data.sr_output_color.get();
      draw_data.motion_vectors = game_device_data.mv.texture.get();
      draw_data.depth_buffer = depth;
      // FSR's and Luma TAA's masks (written by this scene's fill): the same inputs every frame while they're used, as the SR bridge
      // restarts its helper when one changes (null included)
      const bool reactive_mask = IsReactiveMaskUsed(device_data) && game_device_data.mv_reactive.reactive.texture && game_device_data.mv_reactive.transparency.texture;
      draw_data.bias_mask = (reactive_mask ? game_device_data.mv_reactive.reactive.texture.get() : nullptr);
      draw_data.transparency_alpha = (reactive_mask ? game_device_data.mv_reactive.transparency.texture.get() : nullptr);
      // Inputs of the upscaler stay alive even on frames the fill didn't write them (releasing them would restart the helper)
      if (reactive_mask)
      {
         game_device_data.sr_reactive_frame = cb_luma_global_settings.FrameIndex;
      }
      draw_data.render_width = render_width;
      draw_data.render_height = render_height;
      // As applied (pixels, +y down)
      draw_data.jitter_x = game_device_data.mv_jitter[0];
      draw_data.jitter_y = game_device_data.mv_jitter[1];
      draw_data.reset = device_data.force_reset_sr;
      draw_data.output_recreated = game_device_data.sr_output_recreated;
      // FSR needs one on every frame: 60 degrees when projTM gave none (as in Saints Row: The Third Remastered)
      draw_data.vert_fov = float(camera.vert_fov > 0.0 ? camera.vert_fov : (60.0 * M_PI / 180.0));
      if (camera.near_plane > 0.0)
      {
         draw_data.near_plane = float(camera.near_plane);
         draw_data.far_plane = float(camera.far_plane);
      }
      if (!sr_implementations[device_data.sr_type]->Draw(sr_instance_data, native_device_context, draw_data))
         return fail();
      native_device_context->CopySubresourceRegion(scene, 0, 0, 0, 0, device_data.sr_output_color.get(), 0, nullptr);
      game_device_data.sr_output_recreated = false;
      // Not while the SR bridge's helper starts (it copies the color as it is): the scene stays unjittered, SMAA stays on and the next
      // frame resets
      device_data.has_drawn_sr = sr_implementations[device_data.sr_type]->IsReady(sr_instance_data);
      device_data.render_resolution = {float(render_width), float(render_height)};
#if DEVELOPMENT
      g_frame_counts_this_frame.sr_draws++;
#endif
      return true;
   }

   // The upscaler on the scene post reads, before its first pass (immediate context): that pass's t0 (the material target's copy, with
   // the forward draws)
   static void ResolveScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // The post scene: this frame's copy of the material target, else the pass's t0 (the downsample reads the scene there, the god
      // rays mask, first when the sun is in view, reads the depth)
      com_ptr<ID3D11Resource> scene_resource;
      if (game_device_data.mv_scene_copy_dest && game_device_data.mv_scene_copy_source == uint64_t(game_device_data.mv_scene_color.get()))
      {
         scene_resource = reinterpret_cast<ID3D11Resource*>(game_device_data.mv_scene_copy_dest);
      }
      else
      {
         com_ptr<ID3D11ShaderResourceView> scene_srv;
         native_device_context->PSGetShaderResources(0, 1, &scene_srv);
         if (scene_srv)
         {
            scene_srv->GetResource(&scene_resource);
         }
      }
      com_ptr<ID3D11Texture2D> scene;
      if (!scene_resource || FAILED(scene_resource->QueryInterface(&scene)))
         return;
      D3D11_TEXTURE2D_DESC scene_desc;
      scene->GetDesc(&scene_desc);
      const uint32_t render_width = (std::min)(game_device_data.mv_render_size[0], scene_desc.Width);
      const uint32_t render_height = (std::min)(game_device_data.mv_render_size[1], scene_desc.Height);
      if ((scene_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT && scene_desc.Format != DXGI_FORMAT_R16G16B16A16_TYPELESS) || scene_desc.SampleDesc.Count != 1 || render_width == 0 || render_height == 0)
         return;
      com_ptr<ID3D11Resource> depth;
      if (game_device_data.mv_frame_depth)
      {
         game_device_data.mv_frame_depth->GetResource(&depth);
      }
      if (!depth)
         return;

      DrawStateStack<DrawStateStackType::FullGraphics> graphics_state;
      DrawStateStack<DrawStateStackType::Compute> compute_state;
      graphics_state.Cache(native_device_context, device_data.uav_max_count);
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      DrawUpscaler(native_device, native_device_context, device_data, scene.get(), scene_desc, depth.get(), render_width, render_height);
      compute_state.Restore(native_device_context);
      graphics_state.Restore(native_device_context);
   }

   // A draw that writes no mask goes without the mask target a blended draw left bound ("DrawWithJitter"): its pixel shader leaves
   // that target's output undefined, which the max blend would keep. Under an alpha blending state, it also goes without the motion
   // vector target an opaque motion vector draw left bound: that state blends it by an alpha the draw doesn't write ("OnCreateBlendState").
   static void UnbindUnwrittenTargets(ID3D11DeviceContext* native_device_context, SaintsRowTheThirdGameDeviceData* game_device_data, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      const bool reactive_bound = game_device_data->mv_reactive.target.rtv && rtvs[MotionVectorPatches::reactive_slot] == game_device_data->mv_reactive.target.rtv;
      bool blended_motion_vectors_bound = game_device_data->mv.rtv && rtvs[MotionVectorPatches::target_slot] == game_device_data->mv.rtv;
      if (blended_motion_vectors_bound)
      {
         ClassifyBoundBlend(native_device_context, game_device_data);
         blended_motion_vectors_bound = game_device_data->mv_alpha_blended;
      }
      if (!reactive_bound && !blended_motion_vectors_bound)
         return;
      ID3D11RenderTargetView* targets[MotionVectorPatches::reactive_slot] = {};
      for (uint32_t slot = 0; slot < MotionVectorPatches::reactive_slot; slot++)
      {
         targets[slot] = rtvs[slot].get();
      }
      if (blended_motion_vectors_bound)
      {
         targets[MotionVectorPatches::target_slot] = nullptr;
      }
      native_device_context->OMSetRenderTargets(MotionVectorPatches::reactive_slot, targets, dsv);
   }

   // Jitter for the scene's mesh draws without motion vectors (patched vertex shader): the G-buffer, light volumes, depth only and
   // forward draws. Every draw depth tested against the scene takes the same jitter, or jittered and unjittered depths of the same
   // surface fail each other's test. The blended forward draws into the post scene also write FSR's masks. False if it can't (the
   // draw runs untouched).
   static bool DrawWithJitter(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw, const com_ptr<ID3D11RenderTargetView> (&rtvs)[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT], ID3D11DepthStencilView* dsv)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (game_device_data.mv_jitter == std::array<float, 2>{} || !game_device_data.mv_jitter_buffer)
         return false;
      if (!game_device_data.mv_scene_open)
         return false;
      // Meshes only (full screen passes have no vertex buffer or no depth test), into output sized depth (not shadows or reflections)
      if (!dsv)
         return false;
      if (dsv != game_device_data.jitter_dsv)
      {
         uint4 depth_size;
         DXGI_FORMAT unused_format;
         GetResourceInfo(dsv, depth_size, unused_format);
         game_device_data.jitter_dsv = dsv;
         game_device_data.jitter_dsv_scene_sized = depth_size.x == device_data.output_resolution.x && depth_size.y == device_data.output_resolution.y;
      }
      if (!game_device_data.jitter_dsv_scene_sized)
         return false;
      if (!game_device_data.bound_states.DepthTested(native_device_context) || !game_device_data.bound_states.VertexBuffer(native_device_context))
         return false;
      ID3D11VertexShader* const vertex_shader = GetPatchedVertexShader(native_device, cmd_list_data, device_data, original_shader_hashes.vertex_shaders[0]);
      if (!vertex_shader)
         return false;

      const bool has_pixel_shader = cmd_list_data.pipeline_state_original_pixel_shader.handle != 0;
      // A blended forward draw into the post scene (the scene copy, the upscaler's input: the target alone, or with the mask target an
      // earlier one left bound) writes its mask, reactive or transparency & composition, or (alpha blended) its own motion vectors
      const bool masks = IsReactiveMaskUsed(device_data) && game_device_data.mv_reactive.target.rtv;
      std::optional<MotionVectorPatch::ReactiveMode> reactive_mode;
      if ((masks || g_mv_alpha_motion_vectors) && game_device_data.mv_scene_copied && rtvs[0] && has_pixel_shader)
      {
         if (rtvs[0].get() != game_device_data.jitter_rtv)
         {
            com_ptr<ID3D11Resource> color;
            rtvs[0]->GetResource(&color);
            game_device_data.jitter_rtv = rtvs[0].get();
            game_device_data.jitter_rtv_resource = uint64_t(color.get());
         }
         bool scene_target_alone = game_device_data.jitter_rtv_resource == game_device_data.mv_scene_copy_dest;
         for (UINT slot = 1; scene_target_alone && slot < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; slot++)
         {
            scene_target_alone = !rtvs[slot] || (slot == MotionVectorPatches::reactive_slot && rtvs[slot] == game_device_data.mv_reactive.target.rtv);
         }
         if (scene_target_alone)
         {
            ClassifyBoundBlend(native_device_context, &game_device_data);
            reactive_mode = game_device_data.mv_reactive_mode;
         }
         if (reactive_mode)
         {
            // Decals draw with a depth bias and stick to the geometry under them, whose motion vectors are right: no mask. Only these
            // few draws query it, so it isn't tracked.
            com_ptr<ID3D11RasterizerState> rasterizer_state;
            native_device_context->RSGetState(&rasterizer_state);
            D3D11_RASTERIZER_DESC rasterizer_desc = CD3D11_RASTERIZER_DESC(D3D11_DEFAULT);
            if (rasterizer_state)
            {
               rasterizer_state->GetDesc(&rasterizer_desc);
            }
            if (rasterizer_desc.DepthBias != 0)
            {
               reactive_mode.reset();
#if DEVELOPMENT
               g_frame_counts_this_frame.reactive_decal_skips += masks;
#endif
            }
         }
      }
      if (reactive_mode == MotionVectorPatch::ReactiveMode::ALPHA && g_mv_alpha_motion_vectors && DrawWithMotionVectors(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, draw, rtvs, dsv, /*blended*/ true))
         return true;
      if (!masks)
      {
         reactive_mode.reset();
      }

      ID3D11PixelShader* const pixel_shader = (reactive_mode ? GetPatchedPixelShader(native_device, cmd_list_data, device_data, original_shader_hashes.pixel_shaders[0], PixelShaderPatch(PIXEL_SHADER_MASK + uint8_t(*reactive_mode))) : nullptr);
      const bool mask = pixel_shader != nullptr;

      // The patched vertex shader and the jitter stay bound after the draw (see "DrawWithMotionVectors"), with the game's pixel shader
      // (a motion vector draw's is put back), or its mask version and the mask target
      PatchedDraws::BindPatchedShader(native_device_context, vertex_shader, &game_device_data.mv_bound_vertex_shader);
      BindJitter(native_device_context, &game_device_data, false);
      if (pixel_shader)
      {
         PatchedDraws::BindPatchedShader(native_device_context, pixel_shader, &game_device_data.mv_bound_pixel_shader);
         BindJitter(native_device_context, &game_device_data, true);
      }
      else
      {
         PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv_bound_pixel_shader);
      }
      if (mask)
      {
         if (rtvs[MotionVectorPatches::reactive_slot] != game_device_data.mv_reactive.target.rtv)
         {
            ID3D11RenderTargetView* targets[MotionVectorPatches::reactive_slot + 1] = {rtvs[0].get()};
            targets[MotionVectorPatches::reactive_slot] = game_device_data.mv_reactive.target.rtv.get();
            native_device_context->OMSetRenderTargets(MotionVectorPatches::reactive_slot + 1, targets, dsv);
         }
#if DEVELOPMENT
         g_frame_counts_this_frame.reactive_draws++;
#endif
      }
      else
      {
         UnbindUnwrittenTargets(native_device_context, &game_device_data, rtvs, dsv);
      }
      draw();
      return true;
   }

public:
   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new SaintsRowTheThirdGameDeviceData;
#if DEVELOPMENT
      // For the MCP, until "OnDestroyDeviceData": the patched shader caches ("luma_mv_patches"; the refusal reasons are only in
      // ReShade.log, "[SR3 MV]") and the state fixed at present (writable for A/B, until the next present or scene)
      auto& game_device_data = GetGameDeviceData(device_data);
      Mcp::RegisterMotionVectorPatches(&device_data, [&game_device_data]
         {
            // By "PixelShaderPatch"
            static constexpr const char* pixel_shader_patch_names[] = {"MOTION_VECTORS", "POSITION_JITTER", "MASK_ALPHA", "MASK_ADDITIVE", "MASK_ALPHA_MOTION_VECTORS", "MASK_PREMULTIPLIED", "ALPHA_MOTION_VECTORS"};
            static_assert(std::size(pixel_shader_patch_names) == pixel_shader_patch_count);
            std::vector<Mcp::MotionVectorPatchRecord> records;
            const std::shared_lock lock(game_device_data.mv_mutex);
            for (const auto& [hash, shader] : game_device_data.mv_vertex_shaders)
            {
               records.push_back({.hash = hash, .patch = "VS", .patched = shader != nullptr, .refusal = (shader ? "" : "see ReShade.log")});
            }
            for (size_t patch = 0; patch < pixel_shader_patch_count; patch++)
            {
               for (const auto& [hash, shader] : game_device_data.mv_pixel_shaders[patch])
               {
                  records.push_back({.hash = hash, .patch = pixel_shader_patch_names[patch], .patched = shader != nullptr, .refusal = (shader ? "" : "see ReShade.log")});
               }
            }
            return records; });
      Mcp::RegisterDevValue({"sr.active", Mcp::DevValueKind::Toggle, &game_device_data.sr_active, &device_data});
      Mcp::RegisterDevValue({"smaa.t2x_active", Mcp::DevValueKind::Toggle, &game_device_data.t2x_active, &device_data});
      Mcp::RegisterDevValue({"smaa.t2x_phase", Mcp::DevValueKind::Int, &game_device_data.t2x_phase, &device_data, -1, 1});
      Mcp::RegisterDevValue({"msaa.scene", Mcp::DevValueKind::Toggle, &game_device_data.msaa_scene, &device_data});
      Mcp::RegisterDevValue({"mv.jitter_allowed", Mcp::DevValueKind::Toggle, &game_device_data.mv_jitter_allowed, &device_data});
      Mcp::RegisterDevValue({"sr.temporal", Mcp::DevValueKind::Toggle, &game_device_data.sr_temporal, &device_data});
      Mcp::RegisterDevValue({"mv.camera_valid", Mcp::DevValueKind::Toggle, &game_device_data.mv_camera_valid, &device_data});
      Mcp::RegisterDevValue({"mv.jitter_x", Mcp::DevValueKind::Float, &game_device_data.mv_jitter[0], &device_data});
      Mcp::RegisterDevValue({"mv.jitter_y", Mcp::DevValueKind::Float, &game_device_data.mv_jitter[1], &device_data});
      Mcp::RegisterCounters({{"mv.render_width", &game_device_data.mv_render_size[0]}, {"mv.render_height", &game_device_data.mv_render_size[1]},
                               {"mv.fill_frame", &game_device_data.mv_fill_frame}, {"mv.frame_index", &game_device_data.mv_frame_index},
                               {"gtao.width", &game_device_data.gtao_width}, { "gtao.height",
                                  &game_device_data.gtao_height }},
         &device_data);
#endif
   }

   void OnDestroyDeviceData(DeviceData& device_data) override
   {
#if DEVELOPMENT
      Mcp::Unregister(&device_data);
#endif
      Game::OnDestroyDeviceData(device_data);
   }

   // Sharpened alpha (Golus) for alpha to coverage: "o0.a" becomes saturate((a - Alpha_Threshold) / fwidth(a) + 0.5), so
   // coverage is full inside a cut-out and only ramps across its edge pixel; the plain alpha would thin foliage out, since
   // vanilla draws everything above the threshold opaque. In every listed shader rX.w is the tested alpha (the one compared
   // against Alpha_Threshold, cb4[8].x) and rX is dead after the final mul, so the patch reuses it before the ret:
   //   add rX.w, rX.w, -cb4[8].x | deriv_rtx rX.x, rX.w | deriv_rty rX.y, rX.w | add rX.x, |rX.x|, |rX.y|
   //   max rX.x, rX.x, l(0.0001) | div rX.w, rX.w, rX.x | add_sat o0.w, rX.w, l(0.5)
   // The discard stays, so coverage runs 0.5..1 across the edge and the silhouette never grows past vanilla.
   std::unique_ptr<std::byte[]> PatchShaderBytecodeSync(const std::byte* code, size_t& size, reshade::api::pipeline_subobject_type type, uint64_t shader_hash, const std::byte* shader_object, size_t shader_object_size) override
   {
      if (type != reshade::api::pipeline_subobject_type::pixel_shader)
         return nullptr;
      if (std::ranges::binary_search(ui_clamp_pixel_shaders, uint32_t(shader_hash)))
         return DXBC::ClampOutput0(code, &size, DXBC::Output0Clamp::SATURATE);
      constexpr size_t tail_tokens = 9; // mul (8) + ret (1)
      if (!alpha_test_material_pixel_shaders.contains(uint32_t(shader_hash)) || size % sizeof(uint32_t) != 0 || size < tail_tokens * sizeof(uint32_t))
         return nullptr;
      const uint32_t* tail = reinterpret_cast<const uint32_t*>(code) + size / sizeof(uint32_t) - tail_tokens;

      const uint32_t operand_4_component_1d = ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_1D) | ENCODE_D3D10_SB_OPERAND_INDEX_REPRESENTATION(0, D3D10_SB_OPERAND_INDEX_IMMEDIATE32);
      const uint32_t swizzle_mode = ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MODE);
      const bool tail_matches =
         tail[0] == (ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_MUL) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(8)) &&
         tail[1] == (operand_4_component_1d | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) | D3D10_SB_OPERAND_4_COMPONENT_MASK_ALL | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_OUTPUT)) && tail[2] == 0 &&
         (tail[3] & ~D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MASK) == (operand_4_component_1d | swizzle_mode | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP)) &&
         (tail[5] & ~D3D10_SB_OPERAND_4_COMPONENT_SWIZZLE_MASK) == (ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) | swizzle_mode | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER)) && tail[6] == 4 && tail[7] == 1 &&
         tail[8] == (ENCODE_D3D10_SB_OPCODE_TYPE(D3D10_SB_OPCODE_RET) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(1));
      ASSERT_ONCE(tail_matches);
      if (!tail_matches)
         return nullptr;
      const uint32_t r = tail[4];

      std::vector<uint32_t> patch;
      const auto dest = [&](D3D10_SB_OPERAND_TYPE operand_type, uint32_t index, uint32_t component)
      {
         patch.insert(patch.end(), {operand_4_component_1d | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_MASK_MODE) | (D3D10_SB_OPERAND_4_COMPONENT_MASK_X << component) | ENCODE_D3D10_SB_OPERAND_TYPE(operand_type), index});
      };
      const auto src = [&](uint32_t component, D3D10_SB_OPERAND_MODIFIER modifier = D3D10_SB_OPERAND_MODIFIER_NONE)
      {
         const uint32_t token = operand_4_component_1d | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(component) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_TEMP);
         if (modifier == D3D10_SB_OPERAND_MODIFIER_NONE)
         {
            patch.insert(patch.end(), {token, r});
         }
         else
         {
            patch.insert(patch.end(), {token | ENCODE_D3D10_SB_OPERAND_EXTENDED(1), ENCODE_D3D10_SB_EXTENDED_OPERAND_TYPE(D3D10_SB_EXTENDED_OPERAND_MODIFIER) | ENCODE_D3D10_SB_EXTENDED_OPERAND_MODIFIER(modifier), r});
         }
      };
      const auto immediate = [&](float value)
      {
         patch.insert(patch.end(), {ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_1_COMPONENT) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_IMMEDIATE32), std::bit_cast<uint32_t>(value)});
      };
      // Emits the opcode token, then fills in its length once the operands are in.
      const auto instruction = [&](D3D10_SB_OPCODE_TYPE opcode, auto&& operands, bool saturate = false)
      {
         const size_t start = patch.size();
         patch.push_back(0);
         operands();
         patch[start] = ENCODE_D3D10_SB_OPCODE_TYPE(opcode) | ENCODE_D3D10_SB_TOKENIZED_INSTRUCTION_LENGTH(uint32_t(patch.size() - start)) | ENCODE_D3D10_SB_INSTRUCTION_SATURATE(saturate);
      };
      instruction(D3D10_SB_OPCODE_ADD, [&]
         {
         dest(D3D10_SB_OPERAND_TYPE_TEMP, r, D3D10_SB_4_COMPONENT_W);
         src(D3D10_SB_4_COMPONENT_W);
         // -cb4[8].x (Alpha_Threshold)
         patch.insert(patch.end(), {ENCODE_D3D10_SB_OPERAND_NUM_COMPONENTS(D3D10_SB_OPERAND_4_COMPONENT) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECTION_MODE(D3D10_SB_OPERAND_4_COMPONENT_SELECT_1_MODE) | ENCODE_D3D10_SB_OPERAND_4_COMPONENT_SELECT_1(D3D10_SB_4_COMPONENT_X) | ENCODE_D3D10_SB_OPERAND_TYPE(D3D10_SB_OPERAND_TYPE_CONSTANT_BUFFER) | ENCODE_D3D10_SB_OPERAND_INDEX_DIMENSION(D3D10_SB_OPERAND_INDEX_2D) | ENCODE_D3D10_SB_OPERAND_EXTENDED(1),
            ENCODE_D3D10_SB_EXTENDED_OPERAND_TYPE(D3D10_SB_EXTENDED_OPERAND_MODIFIER) | ENCODE_D3D10_SB_EXTENDED_OPERAND_MODIFIER(D3D10_SB_OPERAND_MODIFIER_NEG), 4, 8}); });
      instruction(D3D10_SB_OPCODE_DERIV_RTX, [&]
         { dest(D3D10_SB_OPERAND_TYPE_TEMP, r, D3D10_SB_4_COMPONENT_X); src(D3D10_SB_4_COMPONENT_W); });
      instruction(D3D10_SB_OPCODE_DERIV_RTY, [&]
         { dest(D3D10_SB_OPERAND_TYPE_TEMP, r, D3D10_SB_4_COMPONENT_Y); src(D3D10_SB_4_COMPONENT_W); });
      instruction(D3D10_SB_OPCODE_ADD, [&]
         { dest(D3D10_SB_OPERAND_TYPE_TEMP, r, D3D10_SB_4_COMPONENT_X); src(D3D10_SB_4_COMPONENT_X, D3D10_SB_OPERAND_MODIFIER_ABS); src(D3D10_SB_4_COMPONENT_Y, D3D10_SB_OPERAND_MODIFIER_ABS); });
      instruction(D3D10_SB_OPCODE_MAX, [&]
         { dest(D3D10_SB_OPERAND_TYPE_TEMP, r, D3D10_SB_4_COMPONENT_X); src(D3D10_SB_4_COMPONENT_X); immediate(0.0001f); });
      instruction(D3D10_SB_OPCODE_DIV, [&]
         { dest(D3D10_SB_OPERAND_TYPE_TEMP, r, D3D10_SB_4_COMPONENT_W); src(D3D10_SB_4_COMPONENT_W); src(D3D10_SB_4_COMPONENT_X); });
      instruction(D3D10_SB_OPCODE_ADD, [&]
         { dest(D3D10_SB_OPERAND_TYPE_OUTPUT, 0, D3D10_SB_4_COMPONENT_W); src(D3D10_SB_4_COMPONENT_W); immediate(0.5f); }, true);
#if DEVELOPMENT
      // The same patch for r3, assembled offline and checked with fxc /dumpbin.
      if (r == 3)
      {
         constexpr uint32_t expected[] = {0x09000000, 0x00100082, 0x00000003, 0x0010003A, 0x00000003, 0x8020800A, 0x00000041, 0x00000004, 0x00000008, 0x0500000B, 0x00100012, 0x00000003, 0x0010003A, 0x00000003, 0x0500000C, 0x00100022, 0x00000003, 0x0010003A, 0x00000003, 0x09000000, 0x00100012, 0x00000003, 0x8010000A, 0x00000081, 0x00000003, 0x8010001A, 0x00000081, 0x00000003, 0x07000034, 0x00100012, 0x00000003, 0x0010000A, 0x00000003, 0x00004001, 0x38D1B717, 0x0700000E, 0x00100082, 0x00000003, 0x0010003A, 0x00000003, 0x0010000A, 0x00000003, 0x07002000, 0x00102082, 0x00000000, 0x0010003A, 0x00000003, 0x00004001, 0x3F000000};
         ASSERT_ONCE(patch.size() == std::size(expected) && std::equal(patch.begin(), patch.end(), std::begin(expected)));
      }
#endif

      const size_t patch_size = patch.size() * sizeof(uint32_t);
      const size_t ret_offset = size - sizeof(uint32_t);
      auto new_code = std::make_unique<std::byte[]>(size + patch_size);
      std::memcpy(new_code.get(), code, ret_offset);
      std::memcpy(new_code.get() + ret_offset, patch.data(), patch_size);
      std::memcpy(new_code.get() + ret_offset + patch_size, code + ret_offset, sizeof(uint32_t));
      size += patch_size;
      return new_code;
   }

   // The UI's clamp is bound with the shader; the alpha to coverage variant is swapped in per draw (OnDrawOrDispatch), only where it
   // is safe.
   bool OnBindPatchedShader(DeviceData& device_data, uint32_t shader_hash, reshade::api::pipeline_subobject_type type) override
   {
      return std::ranges::binary_search(ui_clamp_pixel_shaders, shader_hash);
   }

   // An additive or subtractive draw onto the gamma-encoded HDR output (the vint UI's additive / subtractive render modes, the
   // bokeh sprites). Vanilla's UNORM swapchain clipped its result to [0,1]; here it went past the peak over highlights, or negative.
   // The game's draw, then "SR3 Additive Limit PS" / "SR3 Subtractive Limit PS" with blend op MIN / MAX from a copy of the target
   // taken before it (see "Luma_SR3_BlendLimit.hlsl"). False (the game's draw runs alone) when the target or the copy is unusable.
   bool DrawBlendLimited(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data, const std::function<void()>& original_draw_dispatch_func, ID3D11RenderTargetView* target_rtv, ID3D11Resource* target_resource, OutputBlend blend)
   {
      com_ptr<ID3D11Texture2D> target_texture;
      if (FAILED(target_resource->QueryInterface(&target_texture)))
         return false;
      D3D11_TEXTURE2D_DESC desc;
      target_texture->GetDesc(&desc);
      if (desc.SampleDesc.Count != 1 || desc.ArraySize != 1)
         return false;
      auto& game_device_data = GetGameDeviceData(device_data);
      const bool subtractive = blend == OutputBlend::Subtractive;
      const uint32_t limit_pixel_shader = (subtractive ? "SR3 Subtractive Limit PS"_h : "SR3 Additive Limit PS"_h);

      D3D11_TEXTURE2D_DESC base_desc = {};
      if (game_device_data.blend_limit_base.texture)
      {
         game_device_data.blend_limit_base.texture->GetDesc(&base_desc);
      }
      if (base_desc.Width != desc.Width || base_desc.Height != desc.Height || base_desc.Format != desc.Format || base_desc.MipLevels != desc.MipLevels)
      {
         game_device_data.blend_limit_base = {};
         desc.Usage = D3D11_USAGE_DEFAULT;
         desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
         desc.CPUAccessFlags = 0;
         desc.MiscFlags = 0;
         if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &game_device_data.blend_limit_base.texture)) || FAILED(native_device->CreateShaderResourceView(game_device_data.blend_limit_base.texture.get(), nullptr, &game_device_data.blend_limit_base.srv)))
         {
            game_device_data.blend_limit_base = {};
            return false;
         }
      }
      com_ptr<ID3D11BlendState>& blend_state = game_device_data.blend_limit_states[subtractive ? 1 : 0];
      if (!blend_state)
      {
         D3D11_BLEND_DESC blend_desc = {};
         auto& rt = blend_desc.RenderTarget[0];
         rt.BlendEnable = TRUE;
         rt.SrcBlend = rt.DestBlend = rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;
         rt.BlendOp = rt.BlendOpAlpha = (subtractive ? D3D11_BLEND_OP_MAX : D3D11_BLEND_OP_MIN);
         rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
         if (FAILED(native_device->CreateBlendState(&blend_desc, &blend_state)))
            return false;
      }

      native_device_context->CopyResource(game_device_data.blend_limit_base.texture.get(), target_resource);
      game_device_data.blend_limit_frame = cb_luma_global_settings.FrameIndex;
      original_draw_dispatch_func();
      // The shaders are looked up after the game's draw, which runs outside Luma's locks: without them (still compiling, a reload) the
      // draw stays unlimited
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!HasShaders(device_data.native_vertex_shaders, "Copy VS"_h) || !HasShaders(device_data.native_pixel_shaders, limit_pixel_shader))
         return true;
      DrawStateStack<DrawStateStackType::FullGraphics> limit_state;
      limit_state.Cache(native_device_context, device_data.uav_max_count);
      DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), blend_state.get(), nullptr, device_data.native_vertex_shaders.at("Copy VS"_h).get(), device_data.native_pixel_shaders.at(limit_pixel_shader).get(), game_device_data.blend_limit_base.srv.get(), target_rtv, desc.Width, desc.Height);
      limit_state.Restore(native_device_context);
      return true;
   }

   // Draws the final composite, then SMAA and/or RCAS on the canvas it wrote (the swapchain), before DoF, distortion and the UI read it.
   // Anything missing (shaders still compiling, an unexpected target) leaves the composite as the game draws it.
   DrawOrDispatchOverrideType DrawTonemapWithSMAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, bool& updated_cbuffers, const std::function<void()>& original_draw_dispatch_func, UINT depth_slot, bool smaa)
   {
      com_ptr<ID3D11RenderTargetView> canvas_rtv;
      native_device_context->OMGetRenderTargets(1, &canvas_rtv, nullptr);
      com_ptr<ID3D11Resource> canvas_resource;
      if (canvas_rtv)
      {
         canvas_rtv->GetResource(&canvas_resource);
      }
      com_ptr<ID3D11Texture2D> canvas_texture;
      if (!canvas_resource || FAILED(canvas_resource->QueryInterface(&canvas_texture)))
         return DrawOrDispatchOverrideType::None;
      D3D11_TEXTURE2D_DESC canvas_desc;
      canvas_texture->GetDesc(&canvas_desc);
      if (canvas_desc.SampleDesc.Count != 1 || canvas_desc.ArraySize != 1)
         return DrawOrDispatchOverrideType::None;
      auto& game_device_data = GetGameDeviceData(device_data);

      // Without "smaa" (the upscaler already antialiased the scene) only RCAS runs
      bool sharpen = g_rcas_sharpness > 0.f;
      if (!smaa && !sharpen)
         return DrawOrDispatchOverrideType::None;

      D3D11_TEXTURE2D_DESC desc = canvas_desc;
      desc.MipLevels = 1;
      desc.Usage = D3D11_USAGE_DEFAULT;
      desc.CPUAccessFlags = 0;
      desc.MiscFlags = 0;
      D3D11_TEXTURE2D_DESC snapshot_desc = {};
      if (game_device_data.smaa_gamma.texture)
      {
         game_device_data.smaa_gamma.texture->GetDesc(&snapshot_desc);
      }
      if (snapshot_desc.Width != canvas_desc.Width || snapshot_desc.Height != canvas_desc.Height || snapshot_desc.Format != canvas_desc.Format)
      {
         game_device_data.smaa_gamma = {};
         game_device_data.smaa_predication_uav.reset();
         game_device_data.smaa_predication_srv.reset();
         desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
         if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &game_device_data.smaa_gamma.texture)) || FAILED(native_device->CreateShaderResourceView(game_device_data.smaa_gamma.texture.get(), nullptr, &game_device_data.smaa_gamma.srv)))
         {
            game_device_data.smaa_gamma = {};
            return DrawOrDispatchOverrideType::None;
         }
      }
      // Without it SMAA simply runs unpredicated
      if (smaa && !game_device_data.smaa_predication_srv)
      {
         desc.Format = DXGI_FORMAT_R16_FLOAT;
         desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
         com_ptr<ID3D11Texture2D> predication_texture;
         if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &predication_texture)) || FAILED(native_device->CreateUnorderedAccessView(predication_texture.get(), nullptr, &game_device_data.smaa_predication_uav)) || FAILED(native_device->CreateShaderResourceView(predication_texture.get(), nullptr, &game_device_data.smaa_predication_srv)))
         {
            game_device_data.smaa_predication_uav.reset();
            game_device_data.smaa_predication_srv.reset();
         }
      }

      // Predication depth: the final's scene depth at "depth_slot" (R24). Anything else (another format or size, or nothing bound)
      // falls back to plain ULTRA.
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      bool predication_available = smaa && game_device_data.smaa_predication_uav;
#if DEVELOPMENT
      predication_available = predication_available && g_smaa_predication;
#endif
      if (predication_available)
      {
         native_device_context->PSGetShaderResources(depth_slot, 1, &depth_srv);
      }
      if (depth_srv)
      {
         D3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc;
         depth_srv->GetDesc(&depth_srv_desc);
         uint4 depth_size;
         DXGI_FORMAT depth_format;
         GetResourceInfo(depth_srv.get(), depth_size, depth_format);
         if (depth_srv_desc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS || depth_srv_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || depth_size.x != canvas_desc.Width || depth_size.y != canvas_desc.Height)
         {
            depth_srv.reset();
         }
      }

      original_draw_dispatch_func();
      // The shaders are looked up after the game's draw, which runs outside Luma's locks, and held through SMAA so a reload cannot
      // release them mid-use ("DrawSMAA" looks its shaders up with "at"). Without SMAA's (still compiling, a reload) the composite stays
      // as drawn; without RCAS's SMAA runs alone, and without the predication's unpredicated.
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      sharpen = sharpen && PrepareRCAS(native_device, device_data);
      if ((smaa && !HasSMAAShaders(device_data)) || (!smaa && !sharpen))
         return DrawOrDispatchOverrideType::Replaced;
      if (depth_srv && !HasShaders(device_data.native_compute_shaders, "SR3 SMAA Predication CS"_h))
      {
         depth_srv.reset();
      }
      native_device_context->CopyResource(game_device_data.smaa_gamma.texture.get(), canvas_resource.get());
      game_device_data.snapshot_frame = cb_luma_global_settings.FrameIndex;

      if (smaa)
      {
         game_device_data.smaa_frame = cb_luma_global_settings.FrameIndex;
         if (depth_srv)
         {
            DrawStateStack<DrawStateStackType::Compute> predication_state;
            predication_state.Cache(native_device_context, device_data.uav_max_count);
            ID3D11UnorderedAccessView* const predication_uav = game_device_data.smaa_predication_uav.get();
            ID3D11ShaderResourceView* const raw_depth_srv = depth_srv.get();
            native_device_context->CSSetUnorderedAccessViews(0, 1, &predication_uav, nullptr);
            native_device_context->CSSetShaderResources(0, 1, &raw_depth_srv);
            native_device_context->CSSetShader(device_data.native_compute_shaders.at("SR3 SMAA Predication CS"_h).get(), nullptr, 0);
            native_device_context->Dispatch((canvas_desc.Width + 7) / 8, (canvas_desc.Height + 7) / 8, 1);
            predication_state.Restore(native_device_context);
         }

         // SMAA T2x: SMAA into this frame's linear target with the velocity, then the resolve with the previous frame into the canvas. It
         // needs this frame's motion vectors from the fill, at the canvas size, once per frame (a second composite stays 1x). Without
         // them this frame is 1x and the next one doesn't jitter.
         const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
         com_ptr<ID3D11ShaderResourceView> mv_srv;
         if (game_device_data.t2x_active && game_device_data.mv_fill_frame == frame_index)
         {
            const std::shared_lock lock(game_device_data.mv_mutex);
            mv_srv = game_device_data.mv.srv;
         }
         ID3D11VertexShader* copy_vs = nullptr;
         ID3D11PixelShader* t2x_weight_ps = nullptr;
         ID3D11PixelShader* t2x_blend_ps = nullptr;
         ID3D11PixelShader* t2x_resolve_ps = nullptr;
         if (mv_srv)
         {
            copy_vs = FindShader(device_data.native_vertex_shaders, "Copy VS"_h);
            t2x_weight_ps = FindShader(device_data.native_pixel_shaders, "SR3 SMAA T2x Blending Weight Calculation PS"_h);
            t2x_blend_ps = FindShader(device_data.native_pixel_shaders, "SR3 SMAA T2x Neighborhood Blending PS"_h);
            t2x_resolve_ps = FindShader(device_data.native_pixel_shaders, "SR3 SMAA T2x Resolve PS"_h);
         }
         const uint2 canvas_size = {canvas_desc.Width, canvas_desc.Height};
         bool t2x = mv_srv && game_device_data.t2x_frame != frame_index && copy_vs && t2x_weight_ps && t2x_blend_ps && t2x_resolve_ps && GetViewTextureSize(mv_srv.get()) == canvas_size;
         const int t2x_current = int(frame_index & 1);
         bool t2x_history = game_device_data.t2x_frames[0].texture && game_device_data.t2x_frame + 1 == frame_index;
         if (t2x && GetViewTextureSize(game_device_data.t2x_frames[0].srv.get()) != canvas_size)
         {
            t2x_history = false;
            game_device_data.t2x_frames = {};
            // Linear, past 1 in highlights, with the velocity length in alpha
            const D3D11_TEXTURE2D_DESC t2x_desc = {.Width = canvas_desc.Width, .Height = canvas_desc.Height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = {.Count = 1, .Quality = 0}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
            for (auto& frame : game_device_data.t2x_frames)
            {
               if (FAILED(native_device->CreateTexture2D(&t2x_desc, nullptr, &frame.texture)) ||
                   FAILED(native_device->CreateRenderTargetView(frame.texture.get(), nullptr, &frame.rtv)) ||
                   FAILED(native_device->CreateShaderResourceView(frame.texture.get(), nullptr, &frame.srv)))
               {
                  game_device_data.t2x_frames = {};
                  break;
               }
            }
            t2x = game_device_data.t2x_frames[0].texture != nullptr;
         }

         // The SMAA shaders read the canvas size from the Luma settings and the predication scale from the Luma data, in both stages; T2x's
         // subsample indices for the jitter phase (see the scene open) are CustomData4, 0 for 1x
         const float subsample_indices = ((t2x && game_device_data.t2x_phase >= 0) ? float(game_device_data.t2x_phase + 1) : 0.f);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData, 0, 0, depth_srv ? 2.f : 1.f, subsample_indices);
         updated_cbuffers = true;
         const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = t2x_weight_ps, .neighborhood_blending_ps = t2x_blend_ps, .velocity = mv_srv.get()};
         DrawSMAA(native_device, native_device_context, device_data, (t2x ? game_device_data.t2x_frames[t2x_current].rtv.get() : canvas_rtv.get()), game_device_data.smaa_gamma.srv.get(), game_device_data.smaa_gamma.srv.get(), depth_srv ? game_device_data.smaa_predication_srv.get() : nullptr, nullptr, (t2x ? &t2x_passes : nullptr));
         if (t2x)
         {
            // The resolve: t0 this frame, t1 the previous one or this one again without a history, t2 the motion vectors, t3 the snapshot
            // (its alpha is the composite's, see "Luma_SMAA_impl.hlsl"), s0 linear and s1 point; the Luma cbuffers still bound
            DrawStateStack<DrawStateStackType::FullGraphics> resolve_state;
            resolve_state.Cache(native_device_context, device_data.uav_max_count);
            // D3D11 binds a view of a resource still bound for output (the motion vector target) as null
            native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
            ID3D11ShaderResourceView* const resolve_srvs[3] = {game_device_data.t2x_frames[t2x_history ? (t2x_current ^ 1) : t2x_current].srv.get(), mv_srv.get(), game_device_data.smaa_gamma.srv.get()};
            native_device_context->PSSetShaderResources(1, UINT(std::size(resolve_srvs)), resolve_srvs);
            ID3D11SamplerState* const resolve_samplers[2] = {device_data.sampler_state_linear.get(), device_data.sampler_state_point.get()};
            native_device_context->PSSetSamplers(0, UINT(std::size(resolve_samplers)), resolve_samplers);
            DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, copy_vs, t2x_resolve_ps, game_device_data.t2x_frames[t2x_current].srv.get(), canvas_rtv.get(), canvas_desc.Width, canvas_desc.Height, false);
            resolve_state.Restore(native_device_context);
            game_device_data.t2x_frame = frame_index;
         }
      }
#if DEVELOPMENT
      // Calibration aid: SMAA's edge texture (red = horizontal, green = vertical edges) replaces the frame.
      if (smaa && g_smaa_edges_debug && HasShaders(device_data.native_vertex_shaders, "Copy VS"_h) && HasShaders(device_data.native_pixel_shaders, "Copy PS"_h))
      {
         DrawStateStack<DrawStateStackType::FullGraphics> debug_state;
         debug_state.Cache(native_device_context, device_data.uav_max_count);
         DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, device_data.native_vertex_shaders.at("Copy VS"_h).get(), device_data.native_pixel_shaders.at("Copy PS"_h).get(), device_data.managed_resources.shader_resource_views["smaa_edge_detection"_h].get(), canvas_rtv.get(), canvas_desc.Width, canvas_desc.Height, false);
         debug_state.Restore(native_device_context);
         return DrawOrDispatchOverrideType::Replaced;
      }
#endif
      if (sharpen)
      {
         // RCAS sharpens SMAA's output
         if (smaa)
         {
            native_device_context->CopyResource(game_device_data.smaa_gamma.texture.get(), canvas_resource.get());
         }
         DrawRCAS(native_device_context, device_data, game_device_data.smaa_gamma.srv.get(), canvas_rtv.get(), g_rcas_sharpness);
      }
      return DrawOrDispatchOverrideType::Replaced;
   }

   // XeGTAO in place of the first singleframe calculate draw: prefilter, main pass (XeGTAO's or GT-VBAO's) and denoise (two passes, one
   // with an upscaler) on the draw's own inputs (t14 depth, t13 normals, vc0 at b0 for this frame's projection), then a copy into its
   // render target. Returns false, and the native draw runs, when an input, a shader or the scratch is missing.
   bool RunXeGTAO(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, DeviceData& device_data)
   {
      // Held through the dispatches so a shader reload cannot release them mid-use.
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const auto& shaders = device_data.native_compute_shaders;
      if (!HasShaders(shaders, "SR3 XeGTAO Prefilter Depths CS"_h, "SR3 XeGTAO Main Pass CS"_h, "SR3 XeGTAO Denoise Pass 1 CS"_h, "SR3 XeGTAO Denoise Pass 2 CS"_h))
         return false;

      com_ptr<ID3D11ShaderResourceView> normals_srv;
      com_ptr<ID3D11ShaderResourceView> depth_srv;
      com_ptr<ID3D11Buffer> vc0;
      com_ptr<ID3D11RenderTargetView> target_rtv;
      com_ptr<ID3D11DepthStencilView> target_dsv;
      native_device_context->PSGetShaderResources(13, 1, &normals_srv);
      native_device_context->PSGetShaderResources(14, 1, &depth_srv);
      native_device_context->PSGetConstantBuffers(0, 1, &vc0);
      native_device_context->OMGetRenderTargets(1, &target_rtv, &target_dsv);
      if (!normals_srv || !depth_srv || !vc0 || !target_rtv)
         return false;
      com_ptr<ID3D11Resource> target;
      target_rtv->GetResource(&target);
      D3D11_RENDER_TARGET_VIEW_DESC target_rtv_desc;
      target_rtv->GetDesc(&target_rtv_desc);
      uint4 target_size, depth_size, normals_size;
      DXGI_FORMAT unused_format;
      GetResourceInfo(target.get(), target_size, unused_format);
      GetResourceInfo(depth_srv.get(), depth_size, unused_format);
      GetResourceInfo(normals_srv.get(), normals_size, unused_format);
      const uint32_t width = target_size.x;
      const uint32_t height = target_size.y;
      // The final denoiser stores through a typed UAV in the target's own view format, so the copy stays within its format group.
      if (width == 0 || height == 0 || (target_rtv_desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM && target_rtv_desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT))
         return false;
      auto& game_device_data = GetGameDeviceData(device_data);
      // Full-res depth and normals per target pixel (2 at every level; rounded, as a half-res target of an odd size rounds).
      const uint32_t input_scale = (depth_size.x + width / 2) / width;
      if (input_scale == 0 || (depth_size.y + height / 2) / height != input_scale || normals_size.x != depth_size.x || normals_size.y != depth_size.y)
         return false;

      // The upscaler accumulates the lit scene the AO multiplies into: cycle the noise and denoise once (Intel's "XeGTAO.h" with TAA),
      // only once it draws (see "sr_temporal": while the SR bridge's helper starts, the scene isn't accumulated). Without it a
      // moving pattern would boil, so it stays frozen and denoises twice. Full resolution mode (with an upscaler selected, drawing or
      // not, so the resolution and its scratch stay put across menus and loads): every pass at the depth's size, averaged into the
      // target at the end ("downsample_cs"). At half res the upscaler's jitter flips a target pixel's one depth texel between grass
      // blades and the ground: the AO boils.
      // GT-VBAO (XeGTAO's main pass when its shader is missing) always runs at full resolution, as in Saints Row IV, and keeps both
      // denoise passes even with an upscaler: its bitmask noise is coarser.
      const bool gtvbao = g_gtvbao_enable && HasShaders(shaders, "SR3 GT-VBAO Main Pass CS"_h);
      bool full_res = game_device_data.sr_active || gtvbao;
      bool noise_per_frame = game_device_data.sr_temporal;
      bool single_denoise = game_device_data.sr_temporal && !gtvbao;
#if DEVELOPMENT
      const float debug_view = float(g_gtao_debug_view);
      // The A/B overrides (GT-VBAO stays at full resolution)
      if (g_gtao_full_res)
      {
         full_res = gtvbao || g_gtao_full_res == 2;
      }
      if (g_gtao_noise_per_frame)
      {
         noise_per_frame = g_gtao_noise_per_frame == 2;
      }
      if (g_gtao_single_denoise)
      {
         single_denoise = g_gtao_single_denoise == 2;
      }
#else
      const float debug_view = 0.f;
#endif
      if (full_res && !HasShaders(shaders, "SR3 XeGTAO Downsample CS"_h))
         return false;
      const uint32_t work_width = (full_res ? depth_size.x : width), work_height = (full_res ? depth_size.y : height);

      if (game_device_data.gtao_width != work_width || game_device_data.gtao_height != work_height || game_device_data.gtao_format != target_rtv_desc.Format)
      {
         game_device_data.ReleaseGTAOScratch();
         D3D11_TEXTURE2D_DESC desc = {};
         desc.Width = work_width;
         desc.Height = work_height;
         desc.MipLevels = 5; // XE_GTAO_DEPTH_MIP_LEVELS
         desc.ArraySize = 1;
         desc.Format = DXGI_FORMAT_R32_FLOAT;
         desc.SampleDesc.Count = 1;
         desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
         bool ok = SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &game_device_data.gtao_depth_mips_texture)) && SUCCEEDED(native_device->CreateShaderResourceView(game_device_data.gtao_depth_mips_texture.get(), nullptr, &game_device_data.gtao_depth_mips_srv));
         D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
         uav_desc.Format = desc.Format;
         uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
         for (UINT mip = 0; ok && mip < 5; mip++)
         {
            uav_desc.Texture2D.MipSlice = mip;
            ok = SUCCEEDED(native_device->CreateUnorderedAccessView(game_device_data.gtao_depth_mips_texture.get(), &uav_desc, &game_device_data.gtao_depth_mip_uavs[mip]));
         }
         desc.MipLevels = 1;
         desc.Format = DXGI_FORMAT_R8G8_UNORM;
         for (int i = 0; ok && i < 2; i++)
         {
            com_ptr<ID3D11Texture2D> working_texture;
            ok = SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &working_texture)) && SUCCEEDED(native_device->CreateUnorderedAccessView(working_texture.get(), nullptr, &game_device_data.gtao_working_uavs[i])) && SUCCEEDED(native_device->CreateShaderResourceView(working_texture.get(), nullptr, &game_device_data.gtao_working_srvs[i]));
         }
         desc.Width = width;
         desc.Height = height;
         desc.Format = target_rtv_desc.Format;
         ok = ok && SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &game_device_data.gtao_final_texture)) && SUCCEEDED(native_device->CreateUnorderedAccessView(game_device_data.gtao_final_texture.get(), nullptr, &game_device_data.gtao_final_uav));
         if (!ok)
         {
            game_device_data.ReleaseGTAOScratch();
         }
         game_device_data.gtao_width = work_width;
         game_device_data.gtao_height = work_height;
         game_device_data.gtao_format = target_rtv_desc.Format;
      }
      if (!game_device_data.gtao_final_uav)
         return false;

      // "LumaGTAO" (b9) in Luma_SR3_XeGTAO.hlsl, field for field
      struct GTAOKnobs
      {
         float final_value_power;
         float depth_input_scale;
         float radius_override;
         float debug_view;
         float viewport_pixel_size[2];
         float noise_index;
         float downsample_scale;
         float thin_occluder_compensation;
         float padding[3];
      };
      static_assert(sizeof(GTAOKnobs) == 48);
      const GTAOKnobs knobs = {
         .final_value_power = (gtvbao ? g_gtvbao_final_value_power : g_gtao_final_value_power),
         .depth_input_scale = (full_res ? 1.f : float(input_scale)),
         .radius_override = g_gtao_radius_override,
         .debug_view = debug_view,
         .viewport_pixel_size = {1.f / float(work_width), 1.f / float(work_height)},
         .noise_index = (noise_per_frame ? float(cb_luma_global_settings.FrameIndex % 64) : 0.f),
         .downsample_scale = float(input_scale),
         .thin_occluder_compensation = g_gtao_thin_occluder_override,
         .padding = {},
      };
      if (!PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(game_device_data.gtao_knobs_cb), &knobs, sizeof(knobs)))
         return false;

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      ID3D11Buffer* const cbs[] = {vc0.get(), game_device_data.gtao_knobs_cb.get()};
      native_device_context->CSSetConstantBuffers(0, 1, &cbs[0]);
      native_device_context->CSSetConstantBuffers(gtao_knobs_cb_slot, 1, &cbs[1]);
      ID3D11SamplerState* const point_sampler = device_data.sampler_state_point.get();
      native_device_context->CSSetSamplers(0, 1, &point_sampler);

      // Each pass binds its destination UAV before its source SRVs: D3D11 otherwise nulls an SRV that still aliases the
      // previous pass's bound UAV.
      ID3D11ShaderResourceView* const null_srvs[2] = {};
      ID3D11UnorderedAccessView* const null_uavs[5] = {};
      const auto pass = [&](uint32_t shader_name_hash, UINT uav_count, ID3D11UnorderedAccessView* const* uavs, ID3D11ShaderResourceView* const(&srvs)[2], UINT groups_x, UINT groups_y)
      {
         native_device_context->CSSetShaderResources(0, 2, null_srvs);
         native_device_context->CSSetUnorderedAccessViews(0, uav_count, uavs, nullptr);
         native_device_context->CSSetShaderResources(0, 2, srvs);
         native_device_context->CSSetShader(shaders.at(shader_name_hash).get(), nullptr, 0);
         native_device_context->Dispatch(groups_x, groups_y, 1);
         native_device_context->CSSetUnorderedAccessViews(0, uav_count, null_uavs, nullptr);
      };
      ID3D11UnorderedAccessView* const mip_uavs[5] = {game_device_data.gtao_depth_mip_uavs[0].get(), game_device_data.gtao_depth_mip_uavs[1].get(), game_device_data.gtao_depth_mip_uavs[2].get(), game_device_data.gtao_depth_mip_uavs[3].get(), game_device_data.gtao_depth_mip_uavs[4].get()};
      ID3D11UnorderedAccessView* const working_uavs[2] = {game_device_data.gtao_working_uavs[0].get(), game_device_data.gtao_working_uavs[1].get()};
      ID3D11UnorderedAccessView* const final_uav = game_device_data.gtao_final_uav.get();
      pass("SR3 XeGTAO Prefilter Depths CS"_h, 5, mip_uavs, {depth_srv.get(), nullptr}, (work_width + 15) / 16, (work_height + 15) / 16);
      pass((gtvbao ? "SR3 GT-VBAO Main Pass CS"_h : "SR3 XeGTAO Main Pass CS"_h), 1, &working_uavs[0], {game_device_data.gtao_depth_mips_srv.get(), normals_srv.get()}, (work_width + 7) / 8, (work_height + 7) / 8);
      if (full_res)
      {
         // Both denoise passes stay at full res (working 0 -> 1 -> 0), then the average into the target
         pass("SR3 XeGTAO Denoise Pass 1 CS"_h, 1, &working_uavs[1], {game_device_data.gtao_working_srvs[0].get(), nullptr}, (work_width + 15) / 16, (work_height + 7) / 8);
         if (!single_denoise)
         {
            pass("SR3 XeGTAO Denoise Pass 1 CS"_h, 1, &working_uavs[0], {game_device_data.gtao_working_srvs[1].get(), nullptr}, (work_width + 15) / 16, (work_height + 7) / 8);
         }
         pass("SR3 XeGTAO Downsample CS"_h, 1, &final_uav, {game_device_data.gtao_working_srvs[single_denoise ? 1 : 0].get(), nullptr}, (width + 7) / 8, (height + 7) / 8);
      }
      else
      {
         if (!single_denoise)
         {
            pass("SR3 XeGTAO Denoise Pass 1 CS"_h, 1, &working_uavs[1], {game_device_data.gtao_working_srvs[0].get(), nullptr}, (work_width + 15) / 16, (work_height + 7) / 8);
         }
         pass("SR3 XeGTAO Denoise Pass 2 CS"_h, 1, &final_uav, {game_device_data.gtao_working_srvs[single_denoise ? 0 : 1].get(), nullptr}, (work_width + 15) / 16, (work_height + 7) / 8);
      }
#if DEVELOPMENT
      QueueInjectedPassTrace(native_device_context, (gtvbao ? "Luma GT-VBAO" : "Luma XeGTAO"), final_uav);
      if (gtvbao)
      {
         g_frame_counts_this_frame.gtvbao_runs++;
      }
      else if (full_res)
      {
         g_frame_counts_this_frame.gtao_full_res_runs++;
      }
      else
      {
         g_frame_counts_this_frame.gtao_half_res_runs++;
      }
#endif
      compute_state.Restore(native_device_context);

      // The target is still bound as the draw's render target, and a copy into an OM-bound resource is a hazard the runtime
      // does not resolve: unbind around the copy, then give the game its binding back.
      native_device_context->OMSetRenderTargets(0, nullptr, nullptr);
      native_device_context->CopyResource(target.get(), game_device_data.gtao_final_texture.get());
      ID3D11RenderTargetView* const rtv = target_rtv.get();
      native_device_context->OMSetRenderTargets(1, &rtv, target_dsv.get());
      return true;
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      const uint32_t pixel_shader_hash = uint32_t(original_shader_hashes.pixel_shaders[0]);
#if DEVELOPMENT
      if (pixel_shader_hash == ssao_singleframe_calculate_pixel_shader || pixel_shader_hash == ssao_multiframe_calculate_pixel_shader)
      {
         if (g_ssao_calculate_draws_this_frame++ == 0)
         {
            g_ssao_perm_this_frame = pixel_shader_hash;
            CopyBoundPSConstantBuffer(native_device, native_device_context, 0, game_device_data.ssao_vc0_cb);
         }
      }
      if ((stages & reshade::api::shader_stage::compute) != 0)
      {
         if (std::ranges::contains(bokeh_compute_shaders, uint32_t(original_shader_hashes.compute_shaders[0])))
         {
            g_frame_counts_this_frame.bokeh_dispatches++;
         }
      }
      else if (pixel_shader_hash == distortion_01_pixel_shader)
      {
         g_frame_counts_this_frame.distortion_01_draws++;
      }
      else if (pixel_shader_hash == distortion_02_pixel_shader)
      {
         g_frame_counts_this_frame.distortion_02_draws++;
      }
#endif
      if (g_gtao_enable && pixel_shader_hash == ssao_singleframe_calculate_pixel_shader)
      {
         // Decided on the frame's first draw, so the four AO channels never mix XeGTAO and native.
         if (std::exchange(game_device_data.gtao_tried_this_frame, true))
            return game_device_data.gtao_ran_this_frame ? DrawOrDispatchOverrideType::Skip : DrawOrDispatchOverrideType::None;
         game_device_data.gtao_ran_this_frame = RunXeGTAO(native_device, native_device_context, device_data);
         return game_device_data.gtao_ran_this_frame ? DrawOrDispatchOverrideType::Replaced : DrawOrDispatchOverrideType::None;
      }
      if (game_device_data.mv_active && !is_custom_pass && original_draw_dispatch_func && *original_draw_dispatch_func && (stages & reshade::api::shader_stage::vertex) == reshade::api::shader_stage::vertex)
      {
         if (pixel_shader_hash == downsample_pixel_shader || pixel_shader_hash == god_rays_mask_pixel_shader || (game_device_data.mv_scene_copied && post_process_pixel_shaders.contains(pixel_shader_hash)))
         {
            // The first downsample reads a copy of the material target; its source is kept (see "mv_scene_color")
            if (pixel_shader_hash == downsample_pixel_shader && std::exchange(game_device_data.mv_scene_color_wanted, false))
            {
               com_ptr<ID3D11ShaderResourceView> scene_srv;
               native_device_context->PSGetShaderResources(0, 1, &scene_srv);
               game_device_data.mv_scene_color.reset();
               if (scene_srv)
               {
                  scene_srv->GetResource(&game_device_data.mv_scene_color);
               }
               if (game_device_data.mv_scene_color && uint64_t(game_device_data.mv_scene_color.get()) == game_device_data.mv_scene_copy_dest)
               {
                  game_device_data.mv_scene_color = reinterpret_cast<ID3D11Resource*>(game_device_data.mv_scene_copy_source);
               }
            }
            // After a blended draw's fill no marker is left, so this one only matters for the masks
            if (std::exchange(game_device_data.mv_fill_pending, false) && (!game_device_data.mv_markers_filled || IsReactiveMaskUsed(device_data)))
            {
               DispatchMotionVectorFill(native_device, native_device_context, device_data, true);
            }
            if (!game_device_data.mv_frame_ended && game_device_data.sr_active)
            {
               ResolveScene(native_device, native_device_context, device_data);
            }
            game_device_data.mv_frame_ended = true;
            game_device_data.mv_scene_open = false;
         }
         else
         {
            com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
            com_ptr<ID3D11DepthStencilView> dsv;
            native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
            // The sun shadow terms take the jitter out of the NDC they rebuild the position from (see
            // "MotionVectorPatches::PatchPositionJitterPixelShader")
            if (game_device_data.mv_scene_open && std::ranges::contains(position_jitter_pixel_shaders, pixel_shader_hash) && DrawWithPositionJitter(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func))
            {
#if DEVELOPMENT
               g_frame_counts_this_frame.position_jitter_draws++;
#endif
               return DrawOrDispatchOverrideType::Replaced;
            }
            const bool motion_vectors = DrawWithMotionVectors(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
            const bool jittered = motion_vectors || DrawWithJitter(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func, rtvs, dsv.get());
#if DEVELOPMENT
            Mcp::Annotate(cmd_list_data, motion_vectors ? "mv" : (jittered ? "jitter" : "unpatched"));
#endif
            if (jittered)
               return DrawOrDispatchOverrideType::Replaced;
            // Depth off (the god rays, the coronas' sprites)
            UnbindUnwrittenTargets(native_device_context, &game_device_data, rtvs, dsv.get());
         }
      }
      // Every draw without a patched shader: the game's own, if the last patched draw's are still bound
      PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv_bound_vertex_shader);
      PatchedDraws::RestoreGameShader(native_device_context, &game_device_data.mv_bound_pixel_shader);
      // The native bloom constants only feed Luma bloom (and the DEV readout).
      const bool copy_bloom_constants = g_luma_bloom_enable || DEVELOPMENT;
      if (copy_bloom_constants && std::ranges::contains(bloom_brightpass_pixel_shaders, pixel_shader_hash))
      {
         CopyBoundPSConstantBuffer(native_device, native_device_context, 0, game_device_data.bloom_brightpass_vc0_cb);
         CopyBoundPSConstantBuffer(native_device, native_device_context, 4, game_device_data.bloom_brightpass_vc4_cb);
#if DEVELOPMENT
         g_in_bloom_chain = true;
#endif
         return DrawOrDispatchOverrideType::None;
      }
      if (copy_bloom_constants && pixel_shader_hash == bloom_combine_pixel_shader)
      {
         CopyBoundPSConstantBuffer(native_device, native_device_context, 4, game_device_data.bloom_combine_vc4_cb);
#if DEVELOPMENT
         g_in_bloom_chain = false;
#endif
         return DrawOrDispatchOverrideType::None;
      }
      if (copy_bloom_constants && !game_device_data.bloom_source_downsampled && pixel_shader_hash == downsample_pixel_shader)
      {
         game_device_data.bloom_source_downsampled = true;
         CopyBoundPSConstantBuffer(native_device, native_device_context, 4, game_device_data.bloom_source_downsample_vc4_cb);
         return DrawOrDispatchOverrideType::None;
      }
#if DEVELOPMENT
      // The blur and downsample inside the bloom chain, for the constants readout only (the last of each wins).
      if (g_in_bloom_chain && (pixel_shader_hash == blur_pixel_shader || pixel_shader_hash == downsample_pixel_shader))
      {
         CopyBoundPSConstantBuffer(native_device, native_device_context, 4, pixel_shader_hash == blur_pixel_shader ? game_device_data.bloom_blur_vc4_cb : game_device_data.bloom_downsample_vc4_cb);
         return DrawOrDispatchOverrideType::None;
      }
#endif
      if (const auto tonemap = std::ranges::find(tonemap_pixel_shaders, pixel_shader_hash, &TonemapPixelShader::hash); tonemap != std::end(tonemap_pixel_shaders))
      {
         // A 3D scene was composited this frame: Core then shows whether the upscaler ran (the tick next to "Super Resolution")
         device_data.has_drawn_main_post_processing = true;
#if DEVELOPMENT
         g_final_perm = pixel_shader_hash;
         g_finals_this_frame++;
#endif
         if (g_luma_msaa_enable) // only the weighted resolve reads it
            CopyBoundPSConstantBuffer(native_device, native_device_context, 4, game_device_data.composite_tint_cb);

         // Luma bloom from the final's own scene input (t0), bound over the game's Bloom_stage_0 (SR3) / Final_bloom (GooH). The native chain
         // still runs and is simply not read. The prefilter replays the native brightpass and combine on their own
         // constants (copies bound at b0/b4/b5/b6; DrawBloom itself binds only b11). The state stack gives the final back
         // its cbuffers, RT and SRVs.
         if (g_luma_bloom_enable && tonemap->bloom_slot != 0 && game_device_data.bloom_source_downsample_vc4_cb && game_device_data.bloom_brightpass_vc0_cb && game_device_data.bloom_brightpass_vc4_cb && game_device_data.bloom_combine_vc4_cb)
         {
            com_ptr<ID3D11ShaderResourceView> scene_srv;
            native_device_context->PSGetShaderResources(0, 1, &scene_srv);
            const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
            if (scene_srv && HasShaders(device_data.native_vertex_shaders, "Bloom VS"_h) && HasShaders(device_data.native_pixel_shaders, "Bloom Prefilter PS"_h, "Bloom Downsample PS"_h, "Bloom Upsample PS"_h))
            {
               DrawStateStack<DrawStateStackType::FullGraphics> bloom_state;
               bloom_state.Cache(native_device_context, device_data.uav_max_count);
               ID3D11Buffer* const brightpass_vc0 = game_device_data.bloom_brightpass_vc0_cb.get();
               ID3D11Buffer* const tints_vc4[3] = {game_device_data.bloom_brightpass_vc4_cb.get(), game_device_data.bloom_combine_vc4_cb.get(), game_device_data.bloom_source_downsample_vc4_cb.get()};
               native_device_context->PSSetConstantBuffers(0, 1, &brightpass_vc0);
               native_device_context->PSSetConstantBuffers(4, 3, tints_vc4);
               com_ptr<ID3D11ShaderResourceView> bloom_srv;
               // No Karis average: the native source is a plain box, and its 1 / (1 + luminance) weight on this unexposed scene
               // would dim small bright sources about 4x harder than on screen.
               DrawBloom(native_device, native_device_context, device_data, scene_srv.get(), kBloomMips, kBloomSigmas, &bloom_srv);
               bloom_state.Restore(native_device_context);
               if (bloom_srv)
               {
                  ID3D11ShaderResourceView* const bloom = bloom_srv.get();
                  native_device_context->PSSetShaderResources(tonemap->bloom_slot, 1, &bloom);
               }
            }
         }

         // The upscaler replaces SMAA (RCAS still sharpens its output)
         if ((g_smaa_enable || device_data.has_drawn_sr) && original_draw_dispatch_func != nullptr)
            return DrawTonemapWithSMAA(native_device, native_device_context, cmd_list_data, device_data, updated_cbuffers, *original_draw_dispatch_func, tonemap->depth_slot, !device_data.has_drawn_sr);
         return DrawOrDispatchOverrideType::None;
      }
      // The UI and the bokeh sprites onto the swapchain (any off-screen use of the same shaders is left alone): the UI dropped with
      // "Hide Gameplay UI", and an additive or subtractive draw limited to the vanilla UNORM range (see "DrawBlendLimited").
      const bool ui = ui_pixel_shaders.contains(pixel_shader_hash);
      if (ui || pixel_shader_hash == bokeh_sprite_pixel_shader)
      {
         com_ptr<ID3D11RenderTargetView> rtv;
         native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
         if (rtv.get() != game_device_data.output_rtv)
         {
            com_ptr<ID3D11Resource> rtv_resource;
            if (rtv)
            {
               rtv->GetResource(&rtv_resource);
            }
            bool back_buffer = false;
            if (rtv_resource)
            {
               const std::shared_lock lock(device_data.mutex);
               back_buffer = device_data.back_buffers.contains(reinterpret_cast<uintptr_t>(rtv_resource.get()));
            }
            game_device_data.output_rtv = rtv.get();
            game_device_data.output_rtv_back_buffer = back_buffer;
         }
         if (!game_device_data.output_rtv_back_buffer)
            return DrawOrDispatchOverrideType::None;
         if (ui && g_hide_ui)
            return DrawOrDispatchOverrideType::Replaced;
         // The tracked blend state on the immediate context (see "PatchedDraws::BoundStates"), else the bound one
         com_ptr<ID3D11BlendState> queried_blend_state;
         ID3D11BlendState* blend_state = nullptr;
         if (cmd_list_data.is_primary)
         {
            blend_state = game_device_data.bound_states.BlendState(native_device_context);
         }
         else
         {
            native_device_context->OMGetBlendState(&queried_blend_state, nullptr, nullptr);
            blend_state = queried_blend_state.get();
         }
         D3D11_BLEND_DESC blend_desc = {};
         if (blend_state)
         {
            blend_state->GetDesc(&blend_desc);
         }
         const OutputBlend blend = GetOutputBlend(blend_desc.RenderTarget[0]);
         if (blend == OutputBlend::Other || !original_draw_dispatch_func || !*original_draw_dispatch_func)
            return DrawOrDispatchOverrideType::None;
         com_ptr<ID3D11Resource> rtv_resource;
         rtv->GetResource(&rtv_resource);
         if (DrawBlendLimited(native_device, native_device_context, device_data, *original_draw_dispatch_func, rtv.get(), rtv_resource.get(), blend))
         {
#if DEVELOPMENT
            if (ui)
            {
               g_frame_counts_this_frame.blend_limited_ui_draws++;
            }
            else
            {
               g_frame_counts_this_frame.blend_limited_bokeh_draws++;
            }
#endif
            return DrawOrDispatchOverrideType::Replaced;
         }
         return DrawOrDispatchOverrideType::None;
      }

      // Alpha-tested material draws into the MSAA scene get alpha to coverage, with the sharpened alpha above. Only opaque ones
      // (blending off or One/Zero, as foliage): the same shaders also draw alpha-blended decals and windows, whose alpha is their
      // opacity. The game's blend state and shader are handed back after the draw.
      if (!g_luma_msaa_enable || is_custom_pass || original_draw_dispatch_func == nullptr || (stages & reshade::api::shader_stage::pixel) == 0 || !alpha_test_material_pixel_shaders.contains(pixel_shader_hash))
         return DrawOrDispatchOverrideType::None;
      // Without the sharpened-alpha clone (patch rejected or unloaded), coverage from the raw alpha would thin foliage out.
      if (!cmd_list_data.patch_clone_handles.contains(pixel_shader_hash))
         return DrawOrDispatchOverrideType::None;

      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!rtv)
         return DrawOrDispatchOverrideType::None;
      com_ptr<ID3D11BlendState> blend_state;
      FLOAT blend_factor[4];
      UINT sample_mask;
      com_ptr<ID3D11BlendState> a2c_blend_state;
      {
         const std::unique_lock lock(game_device_data.a2c_mutex);
         // 4x+ only: 2x gives just two coverage levels, a coarser edge than vanilla's alpha test.
         if (rtv.get() != game_device_data.a2c_rtv.get())
         {
            com_ptr<ID3D11Resource> rtv_resource;
            rtv->GetResource(&rtv_resource);
            com_ptr<ID3D11Texture2D> rtv_texture;
            D3D11_TEXTURE2D_DESC rtv_texture_desc = {};
            if (SUCCEEDED(rtv_resource->QueryInterface(&rtv_texture)))
            {
               rtv_texture->GetDesc(&rtv_texture_desc);
            }
            game_device_data.a2c_rtv = rtv;
            game_device_data.a2c_rtv_msaa = rtv_texture_desc.SampleDesc.Count >= 4;
         }
         if (!game_device_data.a2c_rtv_msaa)
            return DrawOrDispatchOverrideType::None;
         native_device_context->OMGetBlendState(&blend_state, blend_factor, &sample_mask);
         const auto [entry, inserted] = game_device_data.a2c_blend_states.try_emplace(blend_state.get());
         auto& [game_blend_state, a2c_version] = entry->second;
         if (inserted)
         {
            game_blend_state = blend_state;
            D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
            if (blend_state)
            {
               blend_state->GetDesc(&blend_desc);
            }
            if (IsRTBlendDisabled(blend_desc.RenderTarget[0]))
            {
               blend_desc.AlphaToCoverageEnable = TRUE;
               native_device->CreateBlendState(&blend_desc, &a2c_version);
            }
         }
         a2c_blend_state = a2c_version;
      }
      if (!a2c_blend_state)
         return DrawOrDispatchOverrideType::None;

      cmd_list_data.UseShaderVariant(native_device_context, pixel_shader_hash, reshade::api::shader_stage::pixel, Shader::ShaderVariant::Patched);
      native_device_context->OMSetBlendState(a2c_blend_state.get(), blend_factor, sample_mask);
      (*original_draw_dispatch_func)();
      native_device_context->OMSetBlendState(blend_state.get(), blend_factor, sample_mask);
      cmd_list_data.UseShaderVariant(native_device_context, pixel_shader_hash, reshade::api::shader_stage::pixel, Shader::ShaderVariant::Original);
      return DrawOrDispatchOverrideType::Replaced;
   }

   // The weighted resolve reads the samples of the FP16 MSAA scene target, which the game only ever resolves and may
   // have created without a shader resource bind.
   static bool OnCreateResource(reshade::api::device* device, reshade::api::resource_desc& desc, reshade::api::subresource_data* initial_data, reshade::api::resource_usage initial_state)
   {
      if (desc.type != reshade::api::resource_type::texture_2d || desc.texture.samples <= 1 || (desc.usage & reshade::api::resource_usage::render_target) == 0)
         return false;
      if (desc.texture.format != reshade::api::format::r16g16b16a16_float && desc.texture.format != reshade::api::format::r16g16b16a16_typeless)
         return false;
      desc.usage |= reshade::api::resource_usage::shader_resource;
      return true;
   }

   // The game's one ResolveSubresource (grab_scene_color) resolves the FP16 MSAA scene before the tonemap: draw
   // Core's weighted one instead. Anything else, or a target it cannot bind, keeps the hardware resolve.
   static bool OnResolveTextureRegion(reshade::api::command_list* cmd_list, reshade::api::resource source, uint32_t source_subresource, const reshade::api::subresource_box* source_box, reshade::api::resource dest, uint32_t dest_subresource, uint32_t dest_x, uint32_t dest_y, uint32_t dest_z, reshade::api::format format)
   {
      DeviceData* const device_data_pointer = cmd_list->get_device()->get_private_data<DeviceData>();
      if (!device_data_pointer || !device_data_pointer->game || format != reshade::api::format::r16g16b16a16_float)
         return false;
      DeviceData& device_data = *device_data_pointer;
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.msaa_scene_resolved = true;
      if (!g_luma_msaa_enable || source_subresource != 0 || dest_subresource != 0 || source_box != nullptr || dest_x != 0 || dest_y != 0 || dest_z != 0)
         return false;

      // Held through the draw so a shader reload cannot release them mid-use.
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!DrawMSAAResolve((ID3D11Device*)(cmd_list->get_device()->get_native()), (ID3D11DeviceContext*)(cmd_list->get_native()), device_data, reinterpret_cast<ID3D11Resource*>(source.handle), reinterpret_cast<ID3D11Resource*>(dest.handle), DXGI_FORMAT_R16G16B16A16_FLOAT, nullptr, game_device_data.composite_tint_cb.get()))
         return false;
#if DEVELOPMENT
      g_msaa_resolves_this_frame++;
#endif
      return true;
   }

   void OnInit(bool async) override
   {
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool (the counters are the last complete frame's)
      Mcp::RegisterToggles({{"mv_enable", &g_mv_enable}, {"mv_force_jitter", &g_mv_force_jitter}, {"mv_disable_jitter", &g_mv_disable_jitter}, {"mv_alpha_motion_vectors", &g_mv_alpha_motion_vectors},
         {"mv_buffer_filter", &g_mv_buffer_filter}, {"mv_constants_pool", &g_mv_constants_pool}, {"mv_read_sizes", &g_mv_read_sizes}, {"mv_half_float", &g_mv_half_float},
         {"bound_state_tracking", &g_bound_state_tracking}, {"bound_state_check", &g_bound_state_check}, {"sr_reactive_enable", &g_sr_reactive_enable},
         {"luma_msaa_enable", &g_luma_msaa_enable}, {"smaa_enable", &g_smaa_enable}, {"smaa_t2x", &g_smaa_t2x}, {"smaa_predication", &g_smaa_predication}, {"smaa_edges_debug", &g_smaa_edges_debug},
         {"luma_bloom_enable", &g_luma_bloom_enable}, {"gtao_enable", &g_gtao_enable}, {"gtvbao_enable", &g_gtvbao_enable}, { "hide_ui",
            &g_hide_ui }});
      Mcp::RegisterCounters({{"msaa_resolves", &g_msaa_resolves_last_frame}, {"finals", &g_finals_last_frame}, {"ssao_calculate_draws", &g_ssao_calculate_draws_last_frame},
         {"mv.tiebreak_collisions", &g_mv_tiebreak_collisions_last_frame}, { "mv.bound_state_mismatches",
            &g_bound_state_mismatches_last_frame }});
      Mcp::RegisterValues({{"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f},
         {"rcas_sharpness", &g_rcas_sharpness, 0.f, 1.f}, {"gtao_final_value_power", &g_gtao_final_value_power, 0.3f, 4.5f}, {"gtao_radius_override", &g_gtao_radius_override, 0.f, 5.f},
         {"gtao_thin_occluder_override", &g_gtao_thin_occluder_override, 0.f, 1.f}, {"gtvbao_final_value_power", &g_gtvbao_final_value_power, 0.3f, 4.5f}});
      Mcp::RegisterInts({{"mv_debug_view", &g_mv_debug_view, 0, 2}, {"gtao_debug_view", &g_gtao_debug_view, 0, 4}, {"gtao_noise_per_frame", &g_gtao_noise_per_frame, 0, 2},
         {"gtao_single_denoise", &g_gtao_single_denoise, 0, 2}, {"gtao_full_res", &g_gtao_full_res, 0, 2}});
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.input", smaa_gamma.texture),
         MCP_GAME_TEXTURE("smaa.pred_mask", smaa_predication_srv),
         MCP_GAME_TEXTURE("gtao.depth_mips", gtao_depth_mips_texture),
         MCP_GAME_TEXTURE("gtao.output", gtao_final_texture),
         MCP_GAME_TEXTURE("mv.velocity", mv.texture),
         MCP_GAME_TEXTURE("mv.depth", mv_frame_depth),
         MCP_GAME_TEXTURE("mv.reactive_target", mv_reactive.target.texture),
         MCP_GAME_TEXTURE("mv.reactive", mv_reactive.reactive.texture),
         MCP_GAME_TEXTURE("mv.transparency", mv_reactive.transparency.texture),
         MCP_GAME_TEXTURE("blend_limit.base", blend_limit_base.texture),
         MCP_GAME_TEXTURE("smaa.t2x_frame0", t2x_frames[0].texture),
         MCP_GAME_TEXTURE("smaa.t2x_frame1", t2x_frames[1].texture),
         MCP_GAME_TEXTURE("gtao.working0", gtao_working_srvs[0]),
         MCP_GAME_TEXTURE("gtao.working1", gtao_working_srvs[1]),
         MCP_GAME_TEXTURE("mv.scene", mv_scene_color),
         { "sr.output",
            [](DeviceData& device_data) -> ID3D11DeviceChild*
            { return device_data.sr_output_color.get(); } }});
      const auto& counts = g_frame_counts_last_frame;
      Mcp::RegisterCounters({{"sun_shadow.position_jitter_draws", &counts.position_jitter_draws}, {"blend_limit.ui_draws", &counts.blend_limited_ui_draws},
         {"blend_limit.bokeh_draws", &counts.blend_limited_bokeh_draws}, {"bokeh.dispatches", &counts.bokeh_dispatches}, {"distortion.01_draws", &counts.distortion_01_draws},
         {"distortion.02_draws", &counts.distortion_02_draws}, {"sr.draws", &counts.sr_draws}, {"sr.failures", &counts.sr_failures}, {"mv.fills", &counts.mv_fills}, {"mv.alpha_mv_draws", &counts.alpha_mv_draws},
         {"gtao.half_res_runs", &counts.gtao_half_res_runs}, {"gtao.full_res_runs", &counts.gtao_full_res_runs}, {"gtao.gtvbao_runs", &counts.gtvbao_runs},
         {"mv.reactive_draws", &counts.reactive_draws}, {"mv.reactive_decal_skips", &counts.reactive_decal_skips}, {"mv.flat_cameras", &counts.mv_flat_cameras},
         {"final_hash", &g_final_perm}, { "ssao.calculate_hash",
            &g_ssao_perm }});
      // "luma_trace_list tag=<name>"
      Mcp::RegisterShaderTags("finals", std::ranges::to<std::vector>(tonemap_pixel_shaders | std::views::transform(&TonemapPixelShader::hash)));
      Mcp::RegisterShaderTags("ui", std::ranges::to<std::vector>(ui_pixel_shaders));
      Mcp::RegisterShaderTags("video", video_pixel_shaders);
      Mcp::RegisterShaderTags("post", std::ranges::to<std::vector>(post_process_pixel_shaders));
      Mcp::RegisterShaderTags("sun_shadow", position_jitter_pixel_shaders);
      Mcp::RegisterShaderTags("a2c", std::ranges::to<std::vector>(alpha_test_material_pixel_shaders));
      const uint32_t god_rays[] = {god_rays_mask_pixel_shader, god_rays_blur_pixel_shader};
      Mcp::RegisterShaderTags("god_rays", god_rays);
      const uint32_t bokeh[] = {bokeh_compute_shaders[0], bokeh_compute_shaders[1], bokeh_sprite_pixel_shader, bokeh_sprite_02_pixel_shader};
      Mcp::RegisterShaderTags("bokeh", bokeh);
      const uint32_t distortion[] = {distortion_01_pixel_shader, distortion_02_pixel_shader};
      Mcp::RegisterShaderTags("distortion", distortion);
      const uint32_t ssao[] = {ssao_singleframe_calculate_pixel_shader, ssao_multiframe_calculate_pixel_shader, ssao_blur_apply_pixel_shaders[0], ssao_blur_apply_pixel_shaders[1], ssao_blur_apply_pixel_shaders[2], ssao_blur_apply_pixel_shaders[3]};
      Mcp::RegisterShaderTags("ssao", ssao);
      const uint32_t bloom[] = {bloom_brightpass_pixel_shaders[0], bloom_brightpass_pixel_shaders[1], bloom_combine_pixel_shader, downsample_pixel_shader, blur_pixel_shader};
      Mcp::RegisterShaderTags("bloom", bloom);
      // The first post passes, which end a motion vector frame (with any "post" one after the material target's copy)
      const uint32_t mv_frame_end[] = {downsample_pixel_shader, god_rays_mask_pixel_shader};
      Mcp::RegisterShaderTags("mv_frame_end", mv_frame_end);
#endif
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", '1', true, false, "0 - Vanilla SDR\n1 - Luma HDR (Vanilla+)", 1},
         {"XE_GTAO_QUALITY", '3', true, false, "XeGTAO quality (slice count)\n0 - Low\n1 - Medium\n2 - High\n3 - Very High\n4 - Ultra", 4},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      // The tonemap writes gamma-encoded output and DoF, distortion and UI keep running on it after,
      // so stay in gamma space on float buffers and linearize in the final composition.
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(EARLY_DISPLAY_ENCODING_HASH).SetDefaultValue('0');
      // The no-LUT finals end in pow(1/2.2).
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      // The rl_hdr finals and the Bink video pre-scale the scene by GamePaperWhite/UIPaperWhite, the rl_prim_2d UI stays vanilla.
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // The game binds cb0-cb8.
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;

      // Manual paper-white sliders, not the OS reference level. Core gates the UI one on UI_DRAW_TYPE >= 1.
      use_os_reference_white_level = false;

      // "Super Resolution"'s tooltip: DLSS, FSR and XeSS run in the SR bridge's helper (the game is 32-bit)
      sr_game_tooltip = "DLSS, FSR and XeSS require Luma-Upscaler.exe next to the game's exe (Luma TAA doesn't).\n";

      default_luma_global_game_settings.Dithering = 1.f;
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f; // peak ~165 nits
      default_luma_global_game_settings.BloomIntensity = 1.f;
      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.ColorGradingIntensity = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.HighlightDechroma = 0.f;
      default_luma_global_game_settings.VignetteIntensity = 1.f;
      default_luma_global_game_settings.FilmGrainIntensity = 1.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      // Gat out of Hell's brightpass keeps Bloom_curve_values at c22 and caps its input (Luma_Bloom_impl.hlsl).
      if (g_gat_out_of_hell)
      {
         native_shaders_definitions.at("Bloom Prefilter PS"_h).defines_data.push_back({"GAT_OUT_OF_HELL", "1"});
      }
      // The weighted MSAA resolve in the displayed exposure: last frame's copy of the composite's vc4 ("composite_tint_cb",
      // Tint_color at c1)
      native_shaders_definitions.emplace(CompileTimeStringHash("MSAA Resolve PS"), ShaderDefinition{"Luma_MSAAResolve_PS", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, nullptr, {{"MSAA_RESOLVE_EXPOSURE", "2"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 Motion Vector Fill CS"), ShaderDefinition{"Luma_SR3_MotionVectorFill", reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 SMAA Predication CS"), ShaderDefinition{"Luma_SR3_SMAAPredication", reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 Additive Limit PS"), ShaderDefinition{"Luma_SR3_BlendLimit", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "additive_limit_ps"});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 Subtractive Limit PS"), ShaderDefinition{"Luma_SR3_BlendLimit", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "subtractive_limit_ps"});
      // SMAA T2x's passes in place of Core's blending weight and neighborhood blend PS, and its resolve (see "DrawTonemapWithSMAA")
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 SMAA T2x Blending Weight Calculation PS"), ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_blending_weight_calculation_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 SMAA T2x Neighborhood Blending PS"), ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_neighborhood_blending_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 SMAA T2x Resolve PS"), ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_resolve_ps", {{"SMAA_T2X", "1"}}});
      // XeGTAO passes (Luma_SR3_XeGTAO.hlsl); the two denoisers differ only by XE_GTAO_FINAL_APPLY.
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 XeGTAO Prefilter Depths CS"), ShaderDefinition{"Luma_SR3_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "prefilter_depths16x16_cs"});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 XeGTAO Main Pass CS"), ShaderDefinition{"Luma_SR3_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "main_pass_cs"});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 GT-VBAO Main Pass CS"), ShaderDefinition{"Luma_SR3_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "gtvbao_main_pass_cs"});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 XeGTAO Denoise Pass 1 CS"), ShaderDefinition{"Luma_SR3_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "0"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 XeGTAO Denoise Pass 2 CS"), ShaderDefinition{"Luma_SR3_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "1"}}});
      native_shaders_definitions.emplace(CompileTimeStringHash("SR3 XeGTAO Downsample CS"), ShaderDefinition{"Luma_SR3_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "downsample_cs", {{"XE_GTAO_FINAL_APPLY", "1"}}});
   }

   // Once per DLL load, after "CoreMain" registered the add-on: "OnInit" can run more than once, and a second registration of the same
   // callback would run it twice per event
   static void RegisterEvents()
   {
      reshade::register_event<reshade::addon_event::create_resource>(OnCreateResource);
      reshade::register_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<MotionVectorPatches::target_slot, MotionVectorPatches::reactive_slot, /*repair_per_target_blend*/ false, /*blend_alpha_blended_target*/ true>);
      reshade::register_event<reshade::addon_event::resolve_texture_region>(OnResolveTextureRegion);
      reshade::register_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::register_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::register_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::register_event<reshade::addon_event::bind_pipeline>(PatchedDraws::OnBindPipeline<GetBoundStates>);
      reshade::register_event<reshade::addon_event::push_descriptors>(PatchedDraws::OnPushConstantBuffers<GetBoundStates>);
      reshade::register_event<reshade::addon_event::push_descriptors>(OnPushPixelConstantBuffers);
      reshade::register_event<reshade::addon_event::bind_vertex_buffers>(PatchedDraws::OnBindVertexBuffers<GetBoundStates>);
      reshade::register_event<reshade::addon_event::bind_index_buffer>(PatchedDraws::OnBindIndexBuffer<GetBoundStates>);
   }

   static void UnregisterEvents()
   {
      reshade::unregister_event<reshade::addon_event::create_resource>(OnCreateResource);
      reshade::unregister_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<MotionVectorPatches::target_slot, MotionVectorPatches::reactive_slot, /*repair_per_target_blend*/ false, /*blend_alpha_blended_target*/ true>);
      reshade::unregister_event<reshade::addon_event::resolve_texture_region>(OnResolveTextureRegion);
      reshade::unregister_event<reshade::addon_event::map_buffer_region>(OnMapBufferRegion);
      reshade::unregister_event<reshade::addon_event::unmap_buffer_region>(OnUnmapBufferRegion);
      reshade::unregister_event<reshade::addon_event::destroy_resource>(OnDestroyResource);
      reshade::unregister_event<reshade::addon_event::bind_pipeline>(PatchedDraws::OnBindPipeline<GetBoundStates>);
      reshade::unregister_event<reshade::addon_event::push_descriptors>(PatchedDraws::OnPushConstantBuffers<GetBoundStates>);
      reshade::unregister_event<reshade::addon_event::push_descriptors>(OnPushPixelConstantBuffers);
      reshade::unregister_event<reshade::addon_event::bind_vertex_buffers>(PatchedDraws::OnBindVertexBuffers<GetBoundStates>);
      reshade::unregister_event<reshade::addon_event::bind_index_buffer>(PatchedDraws::OnBindIndexBuffer<GetBoundStates>);
   }

   void LoadConfigs() override
   {
      reshade::get_config_value(nullptr, NAME, "MSAAResolveEnable", g_luma_msaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", g_rcas_sharpness);
      reshade::get_config_value(nullptr, NAME, "BloomEnable", g_luma_bloom_enable);
      reshade::get_config_value(nullptr, NAME, "GTAOEnable", g_gtao_enable);
      reshade::get_config_value(nullptr, NAME, "GTVBAOEnable", g_gtvbao_enable);
      auto& gs = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "Dithering", gs.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", gs.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", gs.VideoAutoHDRBoost);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", gs.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "Exposure", gs.Exposure);
      reshade::get_config_value(nullptr, NAME, "Saturation", gs.Saturation);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", gs.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "Contrast", gs.Contrast);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", gs.HighlightDechroma);
      reshade::get_config_value(nullptr, NAME, "VignetteIntensity", gs.VignetteIntensity);
      reshade::get_config_value(nullptr, NAME, "FilmGrainIntensity", gs.FilmGrainIntensity);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& gs = cb_luma_global_settings.GameSettings;

      ImGui::SeparatorText("Anti-Aliasing");

      const bool sr_active = GetGameDeviceData(device_data).sr_active;

      // The upscaler (Super Resolution, in the Settings tab) replaces MSAA and SMAA: shown off, the saved choices are kept
      ImGui::BeginDisabled(sr_active);
      DrawSettingCheckbox("Luma MSAA Enable", "MSAAResolveEnable", &g_luma_msaa_enable, true, "Replaces the game's MSAA with an HDR-aware one (smoother edges on bright lights, sky, grass, foliage and fences; requires Anti-Aliasing enabled in the game's display settings; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Adds SMAA anti-aliasing on top of the game's own MSAA (or alone with it off; not used with DLSS/FSR/XeSS or Luma TAA).", sr_active);
      ImGui::EndDisabled();
      const bool msaa_scene = GetGameDeviceData(device_data).msaa_scene;
      const bool t2x_unavailable = sr_active || msaa_scene;
      ImGui::BeginDisabled(!g_smaa_enable || t2x_unavailable);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Smoother edges and less shimmering, by blending each frame with the previous one.\nCan look slightly softer in motion. Not used with DLSS/FSR/XeSS, Luma TAA or the game's MSAA (Anti-Aliasing in the game's display settings).", t2x_unavailable);
      ImGui::EndDisabled();
      if (msaa_scene && (device_data.sr_type != SR::Type::None || (g_smaa_enable && g_smaa_t2x)))
      {
         ImGui::TextColored(ImVec4(1.f, 0.6f, 0.f, 1.f), "MSAA is on: DLSS, FSR, XeSS, Luma TAA and SMAA T2x need Anti-Aliasing off in the game's display settings.");
      }

      ImGui::BeginDisabled(!g_smaa_enable && !sr_active);
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &g_rcas_sharpness, 0.f, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off).");
#if DEVELOPMENT
      ImGui::Checkbox("SMAA Predication", &g_smaa_predication);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Finds edges by geometry (the game's scene depth) as well as by brightness.\nKeeps textures sharp while still antialiasing real silhouettes.");
      }
      ImGui::Checkbox("SMAA Edges Debug View", &g_smaa_edges_debug);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Show the edges SMAA smooths (red = horizontal, green = vertical) instead of the frame.\nToggle SMAA Predication to compare: texture detail should lose edges, silhouettes keep them.");
      }
#endif
      ImGui::EndDisabled();

      ImGui::SeparatorText("Grade");

      DrawSettingSlider("Exposure", "Exposure", &gs.Exposure, default_luma_global_game_settings.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &gs.Contrast, default_luma_global_game_settings.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &gs.Saturation, default_luma_global_game_settings.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &gs.HighlightDechroma, default_luma_global_game_settings.HighlightDechroma, 0.f, 1.f, "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");
      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &gs.ColorGradingIntensity, default_luma_global_game_settings.ColorGradingIntensity, 0.f, 1.f, "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      ImGui::SeparatorText("Bloom");

      DrawSettingCheckbox("Luma Bloom Enable", "BloomEnable", &g_luma_bloom_enable, true, "Replaces the game's bloom with a wider, softer HDR bloom.");
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &gs.BloomIntensity, default_luma_global_game_settings.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

      ImGui::SeparatorText("Ambient Occlusion");

      DrawSettingCheckbox("XeGTAO Enable", "GTAOEnable", &g_gtao_enable, true, "Replaces the game's SSAO with XeGTAO (cleaner, more accurate ambient occlusion; requires Ambient Occlusion set to Medium or High in the game's display settings).");
      DrawSettingCheckbox("GT-VBAO Enable", "GTVBAOEnable", &g_gtvbao_enable, false, "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.", !g_gtao_enable, false);
#if DEVELOPMENT || TEST
      ImGui::BeginDisabled(!g_gtao_enable);
      ImGui::SliderFloat("GTAO Final Value Power", &g_gtao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Primary darkness dial (higher = darker AO). 2.2 matches the native SSAO's coverage and mean darkening.");
      }
      ImGui::SliderFloat("GT-VBAO Final Value Power", &g_gtvbao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("GT-VBAO's darkness dial, in place of the one above while GT-VBAO Enable is on.");
      }
      ImGui::SliderFloat("GTAO Radius Override", &g_gtao_radius_override, 0.f, 5.f, "%.3f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("0 = the shader's EFFECT_RADIUS (0.5 m); > 0 overrides it, in metres.");
      }
      ImGui::SliderFloat("GTAO Thin Occluder Compensation", &g_gtao_thin_occluder_override, 0.f, 1.f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("0 = the shader's THIN_OCCLUDER_COMPENSATION (0); > 0 overrides it (Intel: 0-0.7). Higher = samples behind the center\nstop occluding sooner: thin occluders (grass, poles) darken what is behind them less.");
      }
#if DEVELOPMENT // the shader's debug blocks exist in DEVELOPMENT only
      ImGui::Combo("GTAO Debug View", &g_gtao_debug_view, "Off\0Depth gradient\0Normals\0AO x8\0Edges\0");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Draws diagnostics through the game's SSAO apply (multiplied into the lighting). Depth gradient flat or blocky = wrong input;\nNormals: camera-facing surfaces bright, black everywhere = NORMAL_Z_SIGN inverted; AO x8 = spot broad over-occlusion.");
      }
      ImGui::Combo("GTAO Noise Per Frame", &g_gtao_noise_per_frame, "Auto (upscaler)\0Off (frozen)\0On (frame % 64)\0");
      ImGui::Combo("GTAO Single Denoise", &g_gtao_single_denoise, "Auto (upscaler)\0Off (2 passes)\0On (1 pass)\0");
      ImGui::Combo("GTAO Full Resolution", &g_gtao_full_res, "Auto (upscaler)\0Off (half res)\0On\0");
#endif
      ImGui::EndDisabled();
#endif

      ImGui::SeparatorText("Effects");

      // Only Gat out of Hell's finals have a vignette and film grain
      if (g_gat_out_of_hell)
      {
         DrawSettingSlider("Vignette Intensity", "VignetteIntensity", &gs.VignetteIntensity, default_luma_global_game_settings.VignetteIntensity, 0.f, 1.f, "Scales the game's vignette darkening (1 = vanilla, 0 = none).");
         DrawSettingSlider("Film Grain Intensity", "FilmGrainIntensity", &gs.FilmGrainIntensity, default_luma_global_game_settings.FilmGrainIntensity, 0.f, 1.f, "Scales the game's film grain (1 = vanilla, 0 = off).");
      }
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &gs.VideoAutoHDREnable, default_luma_global_game_settings.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");
      ImGui::BeginDisabled(gs.VideoAutoHDREnable <= 0.5f);
      DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &gs.VideoAutoHDRBoost, default_luma_global_game_settings.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      ImGui::EndDisabled();

      DrawSettingCheckbox("Dithering", "Dithering", &gs.Dithering, default_luma_global_game_settings.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");

      ImGui::Checkbox("Hide Gameplay UI", &g_hide_ui);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.bloom_source_downsampled = false;
      game_device_data.gtao_tried_this_frame = false;
      game_device_data.gtao_ran_this_frame = false;
      // The draw cache of the render target view that can go with the swapchain
      game_device_data.output_rtv = nullptr;
      game_device_data.output_rtv_back_buffer = false;
      {
         const std::unique_lock lock(game_device_data.a2c_mutex);
         game_device_data.a2c_rtv.reset();
         game_device_data.a2c_rtv_msaa = false;
      }
      // Turning XeGTAO off gives its scratch back to the 32-bit address space; it is rebuilt on demand.
      if (!g_gtao_enable && game_device_data.gtao_width != 0)
      {
         game_device_data.ReleaseGTAOScratch();
      }
      // The upscaler's history restarts after any frame it didn't draw (menus, loading, just picked). The scene jitters only after a
      // frame it drew (see "sr_temporal"). The selection and the motion vector state are fixed here for the next frame (see
      // "sr_active").
      game_device_data.mv_jitter_allowed = device_data.has_drawn_sr;
      game_device_data.msaa_scene = std::exchange(game_device_data.msaa_scene_resolved, false);
      game_device_data.sr_active = LatchSRFrame(device_data) && !game_device_data.msaa_scene;
      game_device_data.sr_temporal = game_device_data.sr_active && game_device_data.mv_jitter_allowed;
      // SMAA T2x runs the motion vectors and jitter without an upscaler (not on the game's MSAA scene, which has none)
      game_device_data.t2x_phase = -1;
      const bool t2x_was_active = game_device_data.t2x_active;
      game_device_data.t2x_active = g_smaa_enable && g_smaa_t2x && !game_device_data.sr_active && !game_device_data.msaa_scene;
      if (t2x_was_active && !game_device_data.t2x_active)
      {
         game_device_data.t2x_frames = {};
         device_data.release_sr_resources = true; // The motion vector resources too, below
      }
      const bool mv_was_active = game_device_data.mv_active.exchange(game_device_data.sr_active || g_mv_enable || game_device_data.t2x_active);
      if (mv_was_active && !game_device_data.mv_active)
      {
         // The copies stop following the Maps: a draw after the upscaler comes back must find none (zero motion) until its buffer is
         // mapped again, not a stale one
         {
            const std::lock_guard lock(game_device_data.mv_constants_mutex);
            game_device_data.mv_constants.ReleaseUploads();
            game_device_data.mv_constants.Restart();
         }
         game_device_data.mv_objects.Reset();
         game_device_data.mv_camera_valid = false;
         game_device_data.mv_previous_camera_valid = false;
      }
      // None picked: Core freed its upscaler resources and output, ours go too (recreated when an upscaler is picked again)
      if (device_data.sr_type == SR::Type::None && device_data.release_sr_resources.exchange(false) && !g_mv_enable && !game_device_data.t2x_active)
      {
         {
            const std::unique_lock lock(game_device_data.mv_mutex);
            game_device_data.mv = {};
            game_device_data.mv_reactive = {};
         }
         game_device_data.mv_frame_depth.reset();
         game_device_data.mv_fill_buffer.reset();
         game_device_data.mv_jitter_buffer.reset();
         game_device_data.bound_states.jitter_bound = false;
         game_device_data.ps_jitter_bound = false;
         game_device_data.mv_previous_constants = {};
      }
      // SMAA's resources go once it stopped running (the upscaler antialiases, or it's off), the snapshot too once RCAS stopped as well
      if (cb_luma_global_settings.FrameIndex - game_device_data.smaa_frame > idle_release_frames)
      {
         game_device_data.smaa_predication_uav.reset();
         game_device_data.smaa_predication_srv.reset();
         ReleaseSMAAIntermediates(device_data);
      }
      if (cb_luma_global_settings.FrameIndex - game_device_data.snapshot_frame > idle_release_frames)
      {
         game_device_data.smaa_gamma = {};
      }
      // The masks go once the fill stopped writing them (DLSS, the masks off, no scene), like SMAA's resources
      if (game_device_data.mv_reactive.target.texture && cb_luma_global_settings.FrameIndex - game_device_data.sr_reactive_frame > idle_release_frames)
      {
         const std::unique_lock lock(game_device_data.mv_mutex);
         game_device_data.mv_reactive = {};
      }
      // No SMAA T2x frames for a while (menus, videos): its frames go too
      if (game_device_data.t2x_frames[0].texture && cb_luma_global_settings.FrameIndex - game_device_data.t2x_frame > idle_release_frames)
      {
         game_device_data.t2x_frames = {};
      }
      // No limited draw onto the output for a while: its copy (a whole back buffer) goes too
      if (game_device_data.blend_limit_base.texture && cb_luma_global_settings.FrameIndex - game_device_data.blend_limit_frame > idle_release_frames)
      {
         game_device_data.blend_limit_base = {};
      }
      // The pooled constant copies only the pool holds (superseded, no object keeps them) are free for the next ones, as many as the
      // last frame asked for: a burst between two presents (loading screens) would keep its peak otherwise. Without motion vectors, none.
      {
         const std::lock_guard lock(game_device_data.mv_constants_mutex);
         game_device_data.mv_constants.TrimPool(game_device_data.mv_active);
         // The CPU savings' development toggles, for the next frame
         game_device_data.mv_constants.filter = g_mv_buffer_filter;
         game_device_data.mv_constants.pooled = g_mv_constants_pool;
      }
      // A scene no post pass ended ends here: its jitter must not reach the next frame's draws before the G-buffer
      game_device_data.mv_scene_open = false;
      game_device_data.mv_frame_ended = true;
      game_device_data.mv_scene_color_wanted = false;
      game_device_data.mv_fill_pending = false;
      // -1 at native resolution (0 with XeSS) once the upscaler draws; none while the SR bridge's helper starts (SMAA on the unjittered
      // scene)
      SetTextureMipLodBias(nullptr, device_data, (game_device_data.sr_temporal ? SR::GetMipLODBias(device_data.sr_type, device_data.output_resolution.y, device_data.output_resolution.y) : 0.f));
#if DEVELOPMENT
      // "MV Debug View" through Core's debug draw: the motion vector target (absolute values in pixels), or the reactive mask
      {
         const std::shared_lock lock(game_device_data.mv_mutex);
         ID3D11Texture2D* const mv_texture = game_device_data.mv.texture.get();
         ID3D11Texture2D* const reactive_texture = game_device_data.mv_reactive.reactive.texture.get();
         bool shown = false;
         switch (g_mv_debug_view)
         {
         case 1:
            if (mv_texture)
            {
               D3D11_TEXTURE2D_DESC desc;
               mv_texture->GetDesc(&desc);
               debug_draw_auto_clear_texture = false;
               debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace;
               device_data.debug_draw_texture = mv_texture;
               device_data.debug_draw_texture_format = desc.Format;
               device_data.debug_draw_texture_size = {desc.Width, desc.Height, 1, 1};
               shown = true;
            }
            break;
         case 2:
            if (reactive_texture)
            {
               D3D11_TEXTURE2D_DESC desc;
               reactive_texture->GetDesc(&desc);
               debug_draw_auto_clear_texture = false;
               debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::RedOnly;
               debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
               device_data.debug_draw_texture = reactive_texture;
               device_data.debug_draw_texture_format = DXGI_FORMAT_R8_UNORM;
               device_data.debug_draw_texture_size = {desc.Width, desc.Height, 1, 1};
               shown = true;
            }
            break;
         }
         if (!shown && device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == mv_texture || device_data.debug_draw_texture.get() == reactive_texture))
         {
            device_data.debug_draw_texture = nullptr;
         }
      }

      g_msaa_resolves_last_frame = std::exchange(g_msaa_resolves_this_frame, 0);
      g_finals_last_frame = std::exchange(g_finals_this_frame, 0);
      g_frame_counts_last_frame = std::exchange(g_frame_counts_this_frame, {});
      g_bound_state_mismatches_last_frame = std::exchange(game_device_data.bound_states.mismatches, 0);
      game_device_data.bound_states.tracking = g_bound_state_tracking;
      game_device_data.bound_states.check = g_bound_state_check;

      com_ptr<ID3D11DeviceContext> native_device_context;
      native_device->GetImmediateContext(&native_device_context);
      for (auto& readout : game_device_data.bloom_readouts)
      {
         D3D11_MAPPED_SUBRESOURCE mapped;
         if (readout.staging && SUCCEEDED(native_device_context->Map(readout.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
         {
            std::memcpy(readout.value, static_cast<const float*>(mapped.pData) + readout.register_index * 4, sizeof(readout.value));
            native_device_context->Unmap(readout.staging.get(), 0);
         }
         const com_ptr<ID3D11Buffer>& source = game_device_data.*readout.source;
         if (!source)
            continue;
         D3D11_BUFFER_DESC desc;
         source->GetDesc(&desc);
         if (desc.ByteWidth < (readout.register_index + 1) * 16)
            continue;
         if (!readout.staging)
         {
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            native_device->CreateBuffer(&desc, nullptr, &readout.staging);
         }
         if (readout.staging)
         {
            native_device_context->CopyResource(readout.staging.get(), source.get());
         }
      }

      g_ssao_calculate_draws_last_frame = std::exchange(g_ssao_calculate_draws_this_frame, 0);
      g_ssao_frames_since_log++;
      D3D11_MAPPED_SUBRESOURCE mapped;
      if (g_ssao_staging_perm != 0 && SUCCEEDED(native_device_context->Map(game_device_data.ssao_vc0_staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)))
      {
         D3D11_BUFFER_DESC desc;
         game_device_data.ssao_vc0_staging->GetDesc(&desc);
         std::memset(g_ssao_vc0, 0, sizeof(g_ssao_vc0));
         std::memcpy(g_ssao_vc0, mapped.pData, (std::min)(size_t(desc.ByteWidth), sizeof(g_ssao_vc0)));
         native_device_context->Unmap(game_device_data.ssao_vc0_staging.get(), 0);
         g_ssao_perm = std::exchange(g_ssao_staging_perm, 0);

         const auto& c = g_ssao_vc0;
         const bool multiframe = g_ssao_perm == ssao_multiframe_calculate_pixel_shader;
         int length = std::snprintf(g_ssao_readout, sizeof(g_ssao_readout),
            "SSAO vc0 (%s 0x%08X): fade %g, radius_reference %g, projection_scales %g %g, temporal_falloff %g %g, hFOV %.3f vFOV %.3f deg, view z at depth 0 / 1: %g / %g\n"
            "  inv_proj c1 %g %g %g %g | c2 %g %g %g %g | c3 %g %g %g %g | c4 %g %g %g %g",
            multiframe ? "multiframe" : "singleframe", g_ssao_perm, c[0][0], multiframe ? c[14][0] : c[18][0], c[5][0], c[5][1], multiframe ? c[19][0] : 0.f, multiframe ? c[19][1] : 0.f,
            2.f * std::atan(c[1][0]) * 57.29578f, 2.f * std::atan(c[2][1]) * 57.29578f, c[4][2] / c[4][3], (c[3][2] + c[4][2]) / (c[3][3] + c[4][3]),
            c[1][0], c[1][1], c[1][2], c[1][3], c[2][0], c[2][1], c[2][2], c[2][3], c[3][0], c[3][1], c[3][2], c[3][3], c[4][0], c[4][1], c[4][2], c[4][3]);
         // Sample offsets, .xy used (UV = offset * radius): interleave c6-c9 (this is the first draw's set), blue noise c10+.
         for (int i = 6; i < (multiframe ? 14 : 18); i++)
            length += std::snprintf(g_ssao_readout + length, sizeof(g_ssao_readout) - length, "%s%s c%d %g %g (|%g|)", i == 6 || i == 10 ? "\n  " : "", i == 6 ? "interleave" : (i == 10 ? "blue_noise" : ""), i, c[i][0], c[i][1], std::sqrt(c[i][0] * c[i][0] + c[i][1] * c[i][1]));

         // Logged on change only, at most every 30 frames: the FOV animates and the multiframe offsets alternate per frame,
         // so this samples the values rather than logging every change.
         if (g_ssao_frames_since_log >= 30 && std::memcmp(g_ssao_vc0, g_ssao_vc0_logged, sizeof(g_ssao_vc0)) != 0)
         {
            std::memcpy(g_ssao_vc0_logged, g_ssao_vc0, sizeof(g_ssao_vc0));
            g_ssao_frames_since_log = 0;
            reshade::log::message(reshade::log::level::info, g_ssao_readout);
         }
      }
      const uint32_t ssao_perm_copied = std::exchange(g_ssao_perm_this_frame, 0);
      if (ssao_perm_copied != 0 && game_device_data.ssao_vc0_cb)
      {
         D3D11_BUFFER_DESC desc;
         game_device_data.ssao_vc0_cb->GetDesc(&desc);
         D3D11_BUFFER_DESC staging_desc = {};
         if (game_device_data.ssao_vc0_staging)
         {
            game_device_data.ssao_vc0_staging->GetDesc(&staging_desc);
         }
         if (staging_desc.ByteWidth != desc.ByteWidth)
         {
            game_device_data.ssao_vc0_staging.reset();
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            native_device->CreateBuffer(&desc, nullptr, &game_device_data.ssao_vc0_staging);
         }
         if (game_device_data.ssao_vc0_staging)
         {
            native_device_context->CopyResource(game_device_data.ssao_vc0_staging.get(), game_device_data.ssao_vc0_cb.get());
            g_ssao_staging_perm = ssao_perm_copied;
         }
      }
#endif
   }

#if DEVELOPMENT
   void DrawImGuiDevSettings(DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      ImGui::Text("Luma MSAA resolves last frame: %u", g_msaa_resolves_last_frame);

      ImGui::SeparatorText("Final composite DEV readout");
      if (g_final_perm == 0)
      {
         ImGui::Text("no rl_hdr final seen yet");
      }
      else
      {
         ImGui::Text("perm 0x%08X %s  (draws last frame: %u)", g_final_perm, std::ranges::find(tonemap_pixel_shaders, g_final_perm, &TonemapPixelShader::hash)->name, g_finals_last_frame);
         if (ImGui::IsItemHovered())
         {
            ImGui::SetTooltip("The rl_hdr final the game drew last; its HDR path is in Tonemap_0x<hashes> (SR3) or TonemapGOOH_0x######## (Gat out of Hell). Two draws in a frame mean two finals (e.g. a menu over the scene).");
         }
      }

      ImGui::SeparatorText("Motion vector research");
      ImGui::Checkbox("MV Enable", &g_mv_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Redraws the opaque main material pass with the motion vector shaders without an upscaler: camera and object motion\n(each draw finds its own previous frame vc2/vc3). The image must not change; the debug view is black with a static camera\nand lights up only what moves. ReShade.log: patched/refused shaders. Not saved.");
      }
      ImGui::Checkbox("MV Force Jitter", &g_mv_force_jitter);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Jitters the scene (Halton 2/3, 8 phases) without an upscaler, with MV Enable. The image shakes by a subpixel; nothing\nmay flicker or lose pixels, and the debug view stays black with a static camera. Not saved.");
      }
      ImGui::Checkbox("MV Disable Jitter", &g_mv_disable_jitter);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("No projection jitter under the upscaler (it gets zero jitter): isolates artifacts that come from the jitter. Not saved.");
      }
      ImGui::Combo("MV Debug View", &g_mv_debug_view, "Off\0Motion Vectors\0Reactive Mask\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Shows the motion vector target (absolute, in pixels) or the reactive mask through Core's debug draw.");
      }
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Marks the pixels the blended forward draws (particles, coronas) drew, so FSR and Luma TAA trust their history less: all of them\nas reactive (over the threshold), the alpha blended ones (premultiplied or not) also as transparency & composition. Not saved.");
      }
      ImGui::SliderFloat("Reactive Scale", &g_sr_reactive_scale, 0.f, 4.f);
      ImGui::SliderFloat("Reactive Threshold", &g_sr_reactive_threshold, 0.f, 1.f);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Scaled reactivity under it is 0, over it 0.9 (AMD's binary mask; AMD 0.2, default 0.5: lower makes static glows shake). 0: the scaled reactivity itself.");
      }

      ImGui::Text("Blended draws with a mask last frame: %u", g_frame_counts_last_frame.reactive_draws);
      ImGui::Checkbox("MV Buffer Filter", &g_mv_buffer_filter);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("The Map hooks skip unregistered buffers without the lock and the lookups (A/B of the CPU saving). Not saved.");
      }
      ImGui::Checkbox("MV Constants Pool", &g_mv_constants_pool);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("The vc2/vc3 copies are rewritten in place or reused from a pool instead of allocated per Unmap (A/B of the CPU saving). Not saved.");
      }
      ImGui::Checkbox("MV Read Sizes", &g_mv_read_sizes);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("The previous frame's vc2/vc3 upload only the bytes the vertex shader reads (A/B of the CPU saving). Not saved.");
      }
      ImGui::Checkbox("MV Half Float", &g_mv_half_float);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Motion vector target R16G16_FLOAT instead of R32G32_FLOAT (A/B of the GPU saving; the target is recreated). Not saved.");
      }
      {
         const std::lock_guard lock(game_device_data.mv_constants_mutex);
         ImGui::Text("Registered buffers: %zu, pooled constant copies: %zu", game_device_data.mv_constants.entries.size(), game_device_data.mv_constants.pool.size());
      }

      ImGui::SeparatorText("Bloom DEV readout");
      for (const auto& readout : game_device_data.bloom_readouts)
         ImGui::Text("%s: %.4f %.4f %.4f %.4f", readout.name, readout.value[0], readout.value[1], readout.value[2], readout.value[3]);

      ImGui::SeparatorText("SSAO DEV readout");
      ImGui::Text("calculate draws last frame: %u", g_ssao_calculate_draws_last_frame);
      ImGui::TextUnformatted(g_ssao_perm == 0 ? "no SSAO calculate seen yet" : g_ssao_readout);
   }
#endif

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Saints Row: The Third\" and \"Saints Row: Gat out of Hell\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, DLAA, FSR 3 or XeSS native anti-aliasing or Luma TAA, HDR bloom, SMAA (with T2x) and an HDR-aware MSAA with alpha to coverage, and replaces the game's SSAO with XeGTAO or GT-VBAO.\n"
         "Set Ambient Occlusion to Medium or High in the game's display settings for XeGTAO to apply; SMAA works either way.\n"
         "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
         "Thanks to the Luma team and contributors.\n"
         "If you enjoy it, consider donating.");
      ImGui::PopTextWrapPos();

      ImGui::NewLine();
      ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(70, 134, 0, 255));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(70 + 9, 134 + 9, 0, 255));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(70 + 18, 134 + 18, 0, 255));
      static const std::string donation_link = std::string("Buy DristoforColumb a Coffee on ko-fi ") + std::string(ICON_FK_OK);
      if (ImGui::Button(donation_link.c_str()))
      {
         ShellExecuteA(nullptr, "open", "https://ko-fi.com/dristoforcolumb", nullptr, nullptr, SW_SHOWNORMAL);
      }
      ImGui::PopStyleColor(3);

      ImGui::NewLine();
      static const std::string social_link = std::string("Join our \"HDR Den\" Discord ") + std::string(ICON_FK_SEARCH);
      if (ImGui::Button(social_link.c_str()))
      {
         // Unique link for Luma's HDR Den (tracks the origin of people joining); do not share for other purposes.
         static const std::string discord_link = std::string("https://discord.gg/J9fM") + std::string("3EVuEZ");
         ShellExecuteA(nullptr, "open", discord_link.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
      }
      static const std::string contributing_link = std::string("Contribute on Github ") + std::string(ICON_FK_FILE_CODE);
      if (ImGui::Button(contributing_link.c_str()))
      {
         ShellExecuteA(nullptr, "open", "https://github.com/Filoppi/Luma-Framework", nullptr, nullptr, SW_SHOWNORMAL);
      }

      ImGui::NewLine();
      ImGui::Text("Build Date: %s %s", __DATE__, __TIME__);

      ImGui::NewLine();
      ImGui::Text("Credits:"
                  "\n\nMain:"
                  "\nDristoforColumb"
                  "\n\nThird Party:"
                  "\nReShade"
                  "\nImGui"
                  "\nRenoDX (HDR tonemap method)"
                  "\nMacLeod-Boynton hue emulation (RenoDX)"
                  "\nSMAA (Iryoku)"
                  "\nXeGTAO (Intel)"
                  "\nGT-VBAO (Mirko Salm)"
                  "\nAMD FidelityFX (RCAS + FSR)"
                  "\nNVIDIA NGX (DLSS)"
                  "\nIntel XeSS");
   }
};

BOOL APIENTRY DllMain(HMODULE hModule, DWORD ul_reason_for_call, LPVOID lpReserved)
{
   if (ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      Globals::SetGlobals(PROJECT_NAME, "Saints Row: The Third and Gat out of Hell Luma mod", "", 1);
      Globals::DEVELOPMENT_STATE = Globals::ModDevelopmentState::Finished;

      g_gat_out_of_hell = System::GetProcessExecutableName() == "SaintsRowGatOutOfHell.exe"; // Anything else is SR3

      // Gat out of Hell's rl_hdr finals, in "TonemapGOOH_0x########.ps_4_0.hlsl" (Saints Row: The Third's are in their file's name)
      for (const TonemapPixelShader& tonemap : tonemap_pixel_shaders)
      {
         if (std::string_view(tonemap.name).starts_with("GooH"))
         {
            redirected_shader_hashes["TonemapGOOH"].insert(Shader::Hash_NumToStr(tonemap.hash));
         }
      }

      // The game boots into exclusive fullscreen (display.ini "Fullscreen = true"); Core blocks FSE, this makes the window borderless instead.
      force_borderless = true;
      // Per-monitor DPI aware, so the borderless window covers the whole display above 100% scaling instead of a DPI-scaled size
      force_ignore_dpi = true;
      enable_samplers_upgrade = true; // For the upscaler's mip bias (see "OnPresent")

      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      // The swapchain copy the post passes read (swapchain-sized r8g8b8a8_unorm) and, in SR3, the distortion blur (quarter
      // res _srgb; Gat out of Hell's distortion runs inside the final).
      texture_upgrade_formats = {reshade::api::format::r8g8b8a8_unorm};
      if (!g_gat_out_of_hell)
      {
         texture_upgrade_formats.insert(reshade::api::format::r8g8b8a8_unorm_srgb);
      }
      // "No1Px": the Saints Row IV engine presents at 1x1 for a few frames while booting, which also matches the aspect ratio filter.
      texture_format_upgrades_2d_size_filters = 0 | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution | (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainAspectRatio | (uint32_t)TextureFormatUpgrades2DSizeFilters::No1Px;

      game = new SaintsRowTheThird();
   }

   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      SaintsRowTheThird::UnregisterEvents();
   }

   // FALSE when the add-on didn't register with ReShade: then no events either
   if (CoreMain(hModule, ul_reason_for_call, lpReserved) && ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      SaintsRowTheThird::RegisterEvents();
   }

   return TRUE;
}
