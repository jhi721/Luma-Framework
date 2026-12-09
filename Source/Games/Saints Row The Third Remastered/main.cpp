#define GAME_SAINTS_ROW_THE_THIRD_REMASTERED 1

#define GEOMETRY_SHADER_SUPPORT 0
#define DISABLE_AUTO_DEBUGGER 1
// SMAA replaces the game's FXAA (see "DrawSMAAInPlaceOfFXAA")
#define ENABLE_SMAA 1
// SMAA's area texture without the U-shape smoothing (see "Luma_SMAA_impl.hlsl")
#define SMAA_SMOOTH_U_SHAPES 0
// A "Super Resolution" choice next to DLAA, FSR and XeSS, drawn in process on any GPU, on the same inputs
#define ENABLE_LUMA_TAA 1

#include "..\..\Core\core.hpp"
#include "..\..\Core\includes\motion_vector_patch.h" // FSR's masks: "PatchPixelShaderReactive"
#include "..\..\Core\includes\patched_draws.h"       // FSR's masks: "OnCreateBlendState"

namespace
{
   // SRTTR.exe code and data the jitter patches and SR use. The Steam (PE TimeDateStamp 0x60EE85F4), GOG (0x608DDEF7) and Epic (0x617A5EF9) builds
   // have the same camera projection build function (see "CameraBuildDetour()") at different addresses, so it's found by signature and everything else
   // is an offset into it or the target of one of its RIP relative operands. "0x14..." addresses in comments are from the Steam build.
   struct GameAddresses
   {
      uint8_t* camera_build = nullptr;
      uint8_t* camera_counter_increment = nullptr; // inc [rcx+0x59C]
      uint8_t* jitter_pattern_8x = nullptr;
      uint8_t* jitter_index_mask_high_bytes[2] = {};
      int32_t* jitter_mode = nullptr;
      const int32_t* jitter_gate = nullptr;
      bool (*taa_gate)() = nullptr;
   };

   // The head of the Halton lookup that replaces the 8x jitter pattern code (see "InstallHaltonJitterPattern()"): mov eax, [rsi+0x59C];
   // and eax, 15; lea rdx, [rip+0x10]
   constexpr uint8_t halton_stub_prefix[] = {0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, 0x83, 0xE0, 0x0F, 0x48, 0x8D, 0x15, 0x10, 0x00, 0x00, 0x00};

   // All null for an unknown build; only scanned once
   const GameAddresses& GetGameAddresses()
   {
      static const GameAddresses addresses = []()
      {
         GameAddresses result;
         // mov rax, rsp; push rbx; push rbp; push rsi; push rdi; sub rsp, 0xA8; mov edx, [rip+?]; lea rdi, [rip+?];
         // movaps [rax-0x38], xmm6; mov rsi, rcx; movaps [rax-0x48], xmm7; movaps [rax-0x58], xmm8
         // clang-format off
         constexpr std::array<System::BytePattern, 43> camera_build_pattern = {{
            0x48, 0x8B, 0xC4, 0x53, 0x55, 0x56, 0x57, 0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00, 0x8B, 0x15, System::ANY, System::ANY, System::ANY, System::ANY, 0x48, 0x8D,
            0x3D, System::ANY, System::ANY, System::ANY, System::ANY, 0x0F, 0x29, 0x70, 0xC8, 0x48, 0x8B, 0xF1, 0x0F, 0x29, 0x78, 0xB8, 0x44, 0x0F, 0x29, 0x40, 0xA8
         }};
         // clang-format on
         const std::vector<std::byte*> matches = System::ScanModuleForPattern(camera_build_pattern);
         if (matches.size() != 1)
            return result;
         uint8_t* function = reinterpret_cast<uint8_t*>(matches[0]);
         // call taa_gate at +0x11B, cmp [rip+?], -1 (jitter_gate) at +0x128, mov ecx, [rip+?] (jitter_mode) at +0x146
         if (function[0x11B] != 0xE8 || function[0x128] != 0x83 || function[0x129] != 0x3D || function[0x12E] != 0xFF || function[0x146] != 0x8B || function[0x147] != 0x0D)
            return result;
         // The 8x pattern block: mov eax, [rsi+0x59C]; and eax, 0x80000007 ... ja (+0x17) to the shared scaling code, or the Halton lookup a
         // previous load of the addon in this process installed there
         constexpr uint8_t jitter_pattern_8x_start[] = {0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, 0x25, 0x07, 0x00, 0x00, 0x80};
         uint8_t* jitter_pattern_8x = function + 0x175;
         const bool jitter_pattern_8x_original = std::memcmp(jitter_pattern_8x, jitter_pattern_8x_start, sizeof(jitter_pattern_8x_start)) == 0 && jitter_pattern_8x[0x17] == 0x0F && jitter_pattern_8x[0x18] == 0x87;
         if (!jitter_pattern_8x_original && std::memcmp(jitter_pattern_8x, halton_stub_prefix, sizeof(halton_stub_prefix)) != 0)
            return result;
         // The 2x and 4x mask high bytes, 0x00 if a previous load of the addon already patched them
         uint8_t* jitter_index_mask_high_bytes[] = {function + 0x2C6, function + 0x252};
         for (const uint8_t* byte : jitter_index_mask_high_bytes)
         {
            if (*byte != 0x80 && *byte != 0x00)
               return result;
         }
         // Target of the rel32 at "offset", in an instruction that has "trailing_bytes" after it
         const auto rip_target = [function](size_t offset, size_t trailing_bytes)
         { return function + offset + sizeof(int32_t) + trailing_bytes + *reinterpret_cast<const int32_t*>(function + offset); };
         result.camera_build = function;
         result.camera_counter_increment = function - 0x2D0;
         result.jitter_pattern_8x = jitter_pattern_8x;
         std::copy(std::begin(jitter_index_mask_high_bytes), std::end(jitter_index_mask_high_bytes), result.jitter_index_mask_high_bytes);
         result.taa_gate = reinterpret_cast<bool (*)()>(rip_target(0x11C, 0));
         result.jitter_gate = reinterpret_cast<const int32_t*>(rip_target(0x12A, 1));
         result.jitter_mode = reinterpret_cast<int32_t*>(rip_target(0x148, 0));
         return result;
      }();
      return addresses;
   }

   bool game_patches_applied = false;

   // TAA jitter pattern (int, .data, static 1): 0 none, 1 D3D 2x MSAA, 2 4x, 3 8x (switch at 0x14089B886, indexed by the camera's +0x59C counter).
   // The counter starts near -2^24, and the pattern index is taken with a signed modulo ("and reg, 0x8000000N" + sign fixup), so the index is 0 or
   // negative and only entry 0 of each pattern is ever used, once per pattern length (every other frame for the vanilla 2x pattern).
   constexpr int32_t vanilla_jitter_mode = 1;
   constexpr int32_t halton_jitter_mode = 3; // SR, see "InstallHaltonJitterPattern()"

   // "Fix Native TAA Jitter": clearing the sign bit of the 2x and 4x masks (their high bytes, 0x14089BA06 and 0x14089B992) makes the index "counter & N",
   // so every offset of the pattern cycles. The game's TAA is tuned for its 2x pattern: the 8x Halton one of SR makes it flicker.
   bool g_fix_native_taa_jitter = true;

   // Cheap when the bytes already match, so it can run every frame
   void SetJitterIndexFix(bool enable)
   {
      const uint8_t mask_high_byte = (enable ? 0x00 : 0x80);
      for (uint8_t* byte : GetGameAddresses().jitter_index_mask_high_bytes)
      {
         if (byte && *byte != mask_high_byte)
         {
            System::PatchMemory(byte, &mask_high_byte, 1);
         }
      }
   }

   // The 8x pattern code (only reached in jitter mode 3, from 0x14089B8B5 up to the 4x one at 0x14089B987) is replaced with a Halton (2, 3) table lookup,
   // indexed by the camera counter (& 15, which is fine for its negative values), then jumps to the shared code that scales the offset by 0.125 / resolution.
   // Offsets are in 1/16 pixels like the game's patterns (x right, y up). SR reads the resulting projection jitter back from the camera.
   constexpr size_t jitter_pattern_8x_size = 0xD2;
   bool halton_jitter_mode_applied = false; // The game's current state: the mode is process wide, not per device

   // Installed once, while the game still uses the 2x pattern, as the other camera thread might run the 8x one
   void InstallHaltonJitterPattern()
   {
      uint8_t* block = GetGameAddresses().jitter_pattern_8x;
      // Already installed by a previous load of the addon in this process: the "ja" operand read below is table data by now
      if (!block || std::memcmp(block, halton_stub_prefix, sizeof(halton_stub_prefix)) == 0)
         return;
      std::array<uint8_t, jitter_pattern_8x_size> bytes;
      std::memcpy(bytes.data(), block, jitter_pattern_8x_size); // The rest of the block stays original
      // clang-format off
      constexpr uint8_t code[] = {
         0x8B, 0x86, 0x9C, 0x05, 0x00, 0x00, // mov eax, [rsi+0x59C]
         0x83, 0xE0, 0x0F,                   // and eax, 15
         0x48, 0x8D, 0x15, 0x10, 0x00, 0x00, 0x00, // lea rdx, [rip+0x10] (the table, right after this code)
         0xF3, 0x0F, 0x10, 0x0C, 0xC2,       // movss xmm1, [rdx+rax*8] (x)
         0xF3, 0x0F, 0x10, 0x74, 0xC2, 0x04, // movss xmm6, [rdx+rax*8+4] (y)
         0xE9, 0x00, 0x00, 0x00, 0x00,       // jmp to the block's "ja" target (0x14089BA3B), set below
      };
      // clang-format on
      static_assert(std::equal(std::begin(halton_stub_prefix), std::end(halton_stub_prefix), std::begin(code)));
      std::memcpy(bytes.data(), code, sizeof(code));
      const uint8_t* ja_target = block + 0x1D + *reinterpret_cast<const int32_t*>(block + 0x19);
      const int32_t jmp_offset = static_cast<int32_t>(ja_target - (block + sizeof(code)));
      std::memcpy(bytes.data() + sizeof(code) - sizeof(jmp_offset), &jmp_offset, sizeof(jmp_offset));
      for (unsigned int i = 0; i < 16; i++)
      {
         const unsigned int phase = i % SR::GetDefaultJitterPhases();
         const float offset[2] = {SR::HaltonSequence(phase, 2) * 16.f, SR::HaltonSequence(phase, 3) * -16.f};
         std::memcpy(bytes.data() + sizeof(code) + i * sizeof(offset), offset, sizeof(offset));
      }
      System::PatchMemory(block, bytes.data(), jitter_pattern_8x_size);
   }

   // Camera projection build (camera in rcx), called many times per frame on the thread that also issues the frame's draws.
   // It writes the projection at camera+0xE0 (row major): row 1 y scale (cot(fov_y/2)) at +0xF4, row 2 jitter (NDC) at +0x100/+0x104.
   // Near and far are at +0x530/+0x534. The jitter pattern index is the camera's +0x59C counter.
   // Only jitters if TAA passes the gate (0x140908A90) and [0x1411DCF40] == -1.
   using CameraBuildFunc = uint64_t (*)(uint8_t* camera, void* rdx, void* r8, void* r9);
   MinHook::HookedFunction<CameraBuildFunc> camera_build_hook;

   // The values of the last camera built on this thread, copied right after the build so the camera can't be read after being freed
   struct CameraData
   {
      float jitter_x = 0.f; // NDC
      float jitter_y = 0.f; // NDC
      float projection_y_scale = 0.f;
      float near_plane = 0.f;
      float far_plane = 0.f;
      bool valid = false;
   };
   thread_local CameraData last_built_camera;

#if DEVELOPMENT
   // "Log Camera Builds": traces the camera builds and counter increments
   std::atomic<int> camera_log_calls_left = 0;
   using CameraCounterIncrementFunc = void (*)(uint8_t* camera);
   MinHook::HookedFunction<CameraCounterIncrementFunc> camera_counter_increment_hook;

   void CameraCounterIncrementDetour(uint8_t* camera)
   {
      if (camera_log_calls_left > 0)
      {
         char line[128];
         std::snprintf(line, sizeof(line), "[SRTTR JIT] increment tid=%lu camera=%p counter=%d", GetCurrentThreadId(), camera, *reinterpret_cast<const int32_t*>(camera + 0x59C));
         reshade::log::message(reshade::log::level::info, line);
      }
      camera_counter_increment_hook.original(camera);
   }
#endif

   uint64_t CameraBuildDetour(uint8_t* camera, void* rdx, void* r8, void* r9)
   {
#if DEVELOPMENT
      const bool log = camera_log_calls_left > 0 && camera_log_calls_left.fetch_sub(1) > 0;
      const int32_t counter = log ? *reinterpret_cast<const int32_t*>(camera + 0x59C) : 0;
      const bool taa_gate = log && GetGameAddresses().taa_gate();
      const int32_t jitter_gate = log ? *GetGameAddresses().jitter_gate : 0;
#endif
      const uint64_t result = camera_build_hook.original(camera, rdx, r8, r9);
      last_built_camera.jitter_x = *reinterpret_cast<const float*>(camera + 0x100);
      last_built_camera.jitter_y = *reinterpret_cast<const float*>(camera + 0x104);
      last_built_camera.projection_y_scale = *reinterpret_cast<const float*>(camera + 0xF4);
      last_built_camera.near_plane = *reinterpret_cast<const float*>(camera + 0x530);
      last_built_camera.far_plane = *reinterpret_cast<const float*>(camera + 0x534);
      last_built_camera.valid = true;
#if DEVELOPMENT
      if (log)
      {
         const float* row_2 = reinterpret_cast<const float*>(camera + 0x100);
         char line[256];
         std::snprintf(line, sizeof(line), "[SRTTR JIT] build tid=%lu camera=%p counter=%d taa_gate=%d jitter_gate=%d row2=%.9g,%.9g,%.9g,%.9g", GetCurrentThreadId(), camera, counter, int(taa_gate), jitter_gate, row_2[0], row_2[1], row_2[2], row_2[3]);
         reshade::log::message(reshade::log::level::info, line);
      }
#endif
      return result;
   }

   void InstallCameraHooks()
   {
      uint8_t* camera_build = GetGameAddresses().camera_build;
      if (!camera_build || !MinHook::Attach(&camera_build_hook, camera_build, &CameraBuildDetour))
         return;
#if DEVELOPMENT
      uint8_t* camera_counter_increment = GetGameAddresses().camera_counter_increment;
      constexpr uint8_t camera_counter_increment_prologue[] = {0xFF, 0x81, 0x9C, 0x05, 0x00, 0x00}; // inc dword ptr [rcx+0x59C]
      if (std::memcmp(camera_counter_increment, camera_counter_increment_prologue, sizeof(camera_counter_increment_prologue)) == 0)
      {
         MinHook::Attach(&camera_counter_increment_hook, camera_counter_increment, &CameraCounterIncrementDetour);
      }
#endif
   }

   // taa CS perms (RGB, YCoCg, and their exposure normalized versions): t0 color, t1 depth, t3 G-buffer motion vectors, u0 color output, cb10 TAA_PARAMS
   constexpr uint32_t taa_hashes[] = {0xAB470526, 0x629C161F, 0x8E309763, 0x7D190953};

   // hdr_filter compose perms, the last draw of the frame (scene and GUI layer onto the swapchain). Every HDR_DISPLAY one is replaced by the SDR perm's math,
   // so the game's HDR setting does not change the output. The first ones compose the scene, the GUI only ones run in menus (the SDR GUI only one,
   // 0xA283B6FB, stays vanilla).
   constexpr uint32_t compose_hashes[] = {0xFCCD77CD, 0xADB2056B, 0xEB9D7036, 0x50DC2D70, 0x7083C926, 0xCE7FF710, 0xA11A22A3, 0x681958CA, 0x3D126636};
   constexpr uint32_t compose_gui_hashes[] = {0x79D0B6FF, 0x8DFF00F4, 0x3EA6C5A9, 0x1AD38FF6, 0xDEEDDD60, 0x281056F7, 0x818B5759, 0xC165ACD1};

   // hdr_filter tonemap CS perms (LUT and no LUT, with and without luminance output), run in every frame with a scene
   constexpr uint32_t tonemap_hashes[] = {0x941A9154, 0x835784B0, 0xAB466B4A, 0xFEDD50B7};

   constexpr uint32_t sr_inputs_shader_hash = CompileTimeStringHash("SR Inputs");

   // pbr_fxaa, the game's only FXAA pass (in-game Anti-Aliasing = FXAA), replaced by SMAA: t0 = the tonemap output (gamma), RTV = a separate
   // fp16 texture that compose reads
   constexpr uint32_t fxaa_pixel_shader_hash = 0xD928AE8D;
   // ambient, the pass that applies the SSAO: its t0 is the scene depth (R24), which is no longer bound at the FXAA draw, so it's kept for
   // SMAA's predication
   constexpr uint32_t ambient_hash = 0xFD45DCA7;
   // rl_prim_2d_bink_s_01, the Bink video. Which of its targets get AutoHDR: see "Video_0xE85564EB.ps_4_1.hlsl".
   constexpr uint32_t video_hash = 0xE85564EB;
   constexpr uint32_t smaa_predication_shader_hash = CompileTimeStringHash("SRTTR SMAA Predication CS");
   // SMAA T2x's passes in place of Core's blending weight and neighborhood blend PS, its resolve, and the scene's encode and decode around
   // them (see "DrawSMAAT2xOnScene")
   constexpr uint32_t smaa_t2x_weight_shader_hash = CompileTimeStringHash("SRTTR SMAA T2x Blending Weight Calculation PS");
   constexpr uint32_t smaa_t2x_blend_shader_hash = CompileTimeStringHash("SRTTR SMAA T2x Neighborhood Blending PS");
   constexpr uint32_t smaa_t2x_resolve_shader_hash = CompileTimeStringHash("SRTTR SMAA T2x Resolve PS");
   constexpr uint32_t smaa_t2x_encode_shader_hash = CompileTimeStringHash("SRTTR SMAA T2x Scene Encode CS");
   constexpr uint32_t smaa_t2x_decode_shader_hash = CompileTimeStringHash("SRTTR SMAA T2x Scene Decode CS");
   // hdr_filter's bloom prefilter: t0 the luminance buffer, t1 the scene (TAA output, through the distortion), cb10 HDR_PARAMS
   constexpr uint32_t bloom_prefilter_hash = 0xDE507C94;
   bool g_smaa_enable = true;
   bool g_smaa_t2x = false;
#if DEVELOPMENT
   bool g_smaa_predication = true;
   int g_smaa_debug_view = 0; // 0 off, 1 edges, 2 predication
   // Swaps T2x's jitter phases (see "DrawSRInPlaceOfTAA"): if swapped looks worse, the phase sign is right
   bool g_smaa_t2x_flip_phase = false;
   uint32_t g_smaa_t2x_resolves_this_frame = 0;
   uint32_t g_smaa_t2x_resolves_last_frame = 0;
   uint32_t g_smaa_t2x_phase_mismatches = 0; // Since load, see SMAA-T2X-2 in "DrawSRInPlaceOfTAA"
#else
   constexpr bool g_smaa_predication = true;
   constexpr bool g_smaa_t2x_flip_phase = false;
#endif

   // SMAA T2x replaces the game's TAA (in-game Anti-Aliasing = TAA) while no upscaler is selected, Luma TAA included
   bool IsSMAAT2xActive(const DeviceData& device_data)
   {
      return g_smaa_enable && g_smaa_t2x && device_data.sr_type == SR::Type::None;
   }

   // SMAA 1x's passes, T2x's, the resolve's copy VS and the scene's encode and decode, checked at the TAA dispatch and again at the
   // bloom prefilter or the tonemap (a shader reload can come between them). The caller holds "s_mutex_shader_objects".
   bool HasSMAAT2xShaders(const DeviceData& device_data)
   {
      return HasSMAAShaders(device_data) && HasShaders(device_data.native_pixel_shaders, smaa_t2x_weight_shader_hash, smaa_t2x_blend_shader_hash, smaa_t2x_resolve_shader_hash) &&
             HasShaders(device_data.native_vertex_shaders, "Copy VS"_h) && HasShaders(device_data.native_compute_shaders, smaa_t2x_encode_shader_hash, smaa_t2x_decode_shader_hash);
   }

   // ssao_miniengine (MiniEngine SSAO), every quality level's passes: prepare 1/2, interleaved and full-res renders, and the blur-upsample perms.
   // Only the ambient reads their final output (its t2), which XeGTAO writes instead, so they are skipped. Prepare 1 runs first at any level
   // but Off, which only runs a linearize (0xCB8306F1) and clears the SSAO to 1 once.
   constexpr uint32_t ssao_prepare_1_hash = 0x2F4B251B;
   constexpr uint32_t ssao_chain_hashes[] = {ssao_prepare_1_hash, 0xAC38984B, 0x1DEB634A, 0xDE09F597, 0x23EF0DBA, 0x7378361E, 0x07B179C3, 0x7281BC27};
   constexpr UINT ambient_params_cb_slot = 10; // AMBIENT_PARAMS, rebound PS -> CS for XeGTAO
   // XeGTAO passes ("Luma_SRTTR_XeGTAO.hlsl"); the two denoisers differ only by "XE_GTAO_FINAL_APPLY"
   constexpr uint32_t gtao_prefilter_shader_hash = CompileTimeStringHash("SRTTR XeGTAO Prefilter Depths CS");
   constexpr uint32_t gtao_main_shader_hash = CompileTimeStringHash("SRTTR XeGTAO Main Pass CS");
   constexpr uint32_t gtao_denoise_1_shader_hash = CompileTimeStringHash("SRTTR XeGTAO Denoise Pass 1 CS");
   constexpr uint32_t gtao_denoise_2_shader_hash = CompileTimeStringHash("SRTTR XeGTAO Denoise Pass 2 CS");
   // GT-VBAO's visibility bitmask main pass instead of XeGTAO's horizons (see "RunXeGTAO"); prefilter, denoise and the knobs stay XeGTAO's
   constexpr uint32_t gtvbao_main_shader_hash = CompileTimeStringHash("SRTTR GT-VBAO Main Pass CS");
   // Under the AO history: 1 slice with Core's FAST noise at t4
   constexpr uint32_t gtvbao_temporal_main_shader_hash = CompileTimeStringHash("SRTTR GT-VBAO Temporal Main Pass CS");
   // The AO history (see "RunXeGTAO"); b9 = the previous frame's AMBIENT_PARAMS head, Projection to RenderOffset (the shader's
   // "PreviousAmbientParams", c0-c12), b11 = its weight ("LumaGTAOTemporal")
   constexpr uint32_t gtao_temporal_shader_hash = CompileTimeStringHash("SRTTR XeGTAO Temporal Pass CS");
   constexpr UINT previous_ambient_params_cb_slot = 9;
   constexpr UINT gtao_temporal_cb_slot = 11;
   constexpr UINT ambient_params_history_bytes = 13 * 16;
   bool g_gtao_enable = true;
   bool g_gtvbao_enable = false;
   // SMAA's, XeGTAO's and the SR inputs' scratch goes after this many presents without them (~5 s at 120 fps): the in-game Anti-Aliasing runs
   // either SMAA or SR, the in-game SSAO can be off, and menus and loading screens run none. Recreated on their next run.
   constexpr uint32_t idle_release_frames = 600;
   // Calibration knobs, development and test builds tune them (not persisted)
#if DEVELOPMENT || TEST
   float g_gtao_final_value_power = 1.2f;   // With "EFFECT_RADIUS" 0.4 (see "Luma_SRTTR_XeGTAO.hlsl" for how it compares to the vanilla SSAO)
   float g_gtvbao_final_value_power = 0.6f; // GT-VBAO's own power: ~1.1x XeGTAO's darkening, as in Saints Row: The Third
   float g_gtao_radius_override = 0.f;      // > 0 overrides the shader's EFFECT_RADIUS (metres)
   float g_gtao_history_weight = 0.9f;      // The AO history's weight while the noise cycles, 0 turns it off (the siblings' 0.9)
#else
   constexpr float g_gtao_final_value_power = 1.2f;
   constexpr float g_gtvbao_final_value_power = 0.6f;
   constexpr float g_gtao_radius_override = 0.f;
   constexpr float g_gtao_history_weight = 0.9f;
#endif
#if DEVELOPMENT
   int g_gtao_debug_view = 0; // 0 off, 1 depth gradient, 2 normals, 3 AO x8, 4 edges
   // The last complete frame's, for the MCP: the game's SSAO chain, XeGTAO in its place, its history pass, the game's TAA pass (vanilla, SR or
   // SMAA T2x) ran (0/1), SMAA draws in place of FXAA, Bink video draws
   uint32_t g_ssao_chain_last_frame = 0;
   uint32_t g_gtao_ran_last_frame = 0;
   // The AO history's frame: it ran, restarted (weight 0), read the G-buffer's object motion, GT-VBAO took the 1-slice FAST noise pass
   uint32_t g_gtao_history_ran_this_frame = 0;
   uint32_t g_gtao_history_ran_last_frame = 0;
   uint32_t g_gtao_history_restart_this_frame = 0;
   uint32_t g_gtao_history_restart_last_frame = 0;
   uint32_t g_gtao_history_object_motion_this_frame = 0;
   uint32_t g_gtao_history_object_motion_last_frame = 0;
   uint32_t g_gtvbao_fast_noise_this_frame = 0;
   uint32_t g_gtvbao_fast_noise_last_frame = 0;
   uint32_t g_taa_ran_last_frame = 0;
   uint32_t g_smaa_draws_this_frame = 0;
   uint32_t g_smaa_draws_last_frame = 0;
   uint32_t g_video_draws_this_frame = 0;
   uint32_t g_video_draws_last_frame = 0;
#else
   constexpr int g_gtao_debug_view = 0;
#endif

   // The four XeGTAO passes are compiled. The caller holds "s_mutex_shader_objects".
   bool HasXeGTAOShaders(const DeviceData& device_data)
   {
      return HasShaders(device_data.native_compute_shaders, gtao_prefilter_shader_hash, gtao_main_shader_hash, gtao_denoise_1_shader_hash, gtao_denoise_2_shader_hash);
   }

   // A 2D texture with the views asked for (and the texture itself, if asked). The outputs are only written when everything was created.
   // com_ptr overloads "&" (it yields the raw out pointer), so callers pass the members with std::addressof.
   bool CreateTextureWithViews(ID3D11Device* native_device, const D3D11_TEXTURE2D_DESC& desc,
      com_ptr<ID3D11UnorderedAccessView>* uav, com_ptr<ID3D11ShaderResourceView>* srv = nullptr,
      com_ptr<ID3D11Texture2D>* texture = nullptr, com_ptr<ID3D11RenderTargetView>* rtv = nullptr)
   {
      com_ptr<ID3D11Texture2D> new_texture;
      com_ptr<ID3D11UnorderedAccessView> new_uav;
      com_ptr<ID3D11ShaderResourceView> new_srv;
      com_ptr<ID3D11RenderTargetView> new_rtv;
      if (FAILED(native_device->CreateTexture2D(&desc, nullptr, &new_texture)) || (uav && FAILED(native_device->CreateUnorderedAccessView(new_texture.get(), nullptr, &new_uav))) ||
          (srv && FAILED(native_device->CreateShaderResourceView(new_texture.get(), nullptr, &new_srv))) || (rtv && FAILED(native_device->CreateRenderTargetView(new_texture.get(), nullptr, &new_rtv))))
         return false;
      if (uav)
      {
         *uav = new_uav;
      }
      if (srv)
      {
         *srv = new_srv;
      }
      if (rtv)
      {
         *rtv = new_rtv;
      }
      if (texture)
      {
         *texture = new_texture;
      }
      return true;
   }

   // Jitter sign conventions and the motion vectors jitter flag, tunable in development builds. The game's MVs have no jitter: with a static
   // camera, both the TAA reprojection (cb10 matReprojection) and the object MVs are ~0 while the jitter moves the image by up to ~0.9 pixels.
#if DEVELOPMENT
   bool sr_flip_jitter_x = false;
   bool sr_flip_jitter_y = false;
   bool sr_mvs_jittered = false;
   // The MVs SR gets: 0 the game's (object MVs, the camera elsewhere), 1 the camera everywhere, 2 object MVs only, 3 none (see "Luma_SRTTR_SRInputs.hlsl")
   int g_sr_mv_mode = 0;
   int g_mv_debug_view = 0; // Core's debug draw of 1 the SR motion vectors, 2 the reactive mask (see "OnPresent")
#else
   constexpr bool sr_flip_jitter_x = false;
   constexpr bool sr_flip_jitter_y = false;
   constexpr bool sr_mvs_jittered = false;
   constexpr int g_sr_mv_mode = 0;
#endif

   // FSR's and Luma TAA's reactive and transparency & composition masks, from the alpha blended draws into the scene color between
   // the ambient and the TAA dispatch (particles, their low resolution composite, glass): they write no motion vectors (the G-buffer
   // pass does), so the upscaler would keep the history of what's behind them. Their pixel shaders get Core's mask output
   // ("MotionVectorPatch::PatchPixelShaderReactive") at "reactive_slot", past the G-buffer's 4 targets, which every game blend state
   // max blends ("PatchedDraws::OnCreateBlendState"; its motion vector target, "unused_target_slot", is never bound here).
   constexpr uint32_t reactive_slot = 4;
   constexpr uint32_t unused_target_slot = 5;
   // The reactive patches only read "target_slot" (the game's targets must be below it) and the input registers (below the position's)
   constexpr MotionVectorPatch::Layout reactive_layout = {.object_slot = 0, .current_position_register = 32, .previous_position_register = 32, .target_slot = reactive_slot};
#if DEVELOPMENT
   bool g_sr_reactive_enable = true;
   float g_sr_reactive_scale = 1.f;      // The blended draws' reactivity, scaled (AMD's default 1)
   float g_sr_reactive_threshold = 0.5f; // Under it 0, over it 0.9 (AMD's 0.2; Saints Row IV's 0.5: lower shakes static glows); 0: the scaled reactivity
   uint32_t g_reactive_draws_this_frame = 0;
   uint32_t g_reactive_draws_last_frame = 0;
   uint32_t g_reactive_depth_tested_skips_this_frame = 0; // Depth tested blended draws, world meshes (see "DrawWithReactiveMask")
   uint32_t g_reactive_depth_tested_skips_last_frame = 0;
   uint32_t g_reactive_unpatched_this_frame = 0; // Blended draws whose pixel shader Core can't patch
   uint32_t g_reactive_unpatched_last_frame = 0;
#else
   constexpr bool g_sr_reactive_enable = true;
   constexpr float g_sr_reactive_scale = 1.f;
   constexpr float g_sr_reactive_threshold = 0.5f;
#endif
} // namespace

#if DEVELOPMENT
namespace
{
   // Engine values without a setting, written straight into the exe (live, not saved). Each knob registers only on a single match, so
   // builds whose code differs (GOG, Epic) go without it. Called at the first present, once SteamStub has unpacked the game code.
   void RegisterExeDevKnobs()
   {
      // Particle resolution mode (int, .data, static 1, read every frame at 0x14090E0FD):
      // 0 all particles half res, 1 per material split (flags 0x40/0x20 go half res), 2 all full res and no upsample.
      // mov edx, [rip+?] (mode); mov rcx, rax; call ?; cmp [rip+?], 2 (mode); je +0xC; lea rcx, [rsi+0x9F018] (the upsample object)
      // clang-format off
      constexpr std::array<System::BytePattern, 30> particle_mode_pattern = {{
         0x8B, 0x15, System::ANY, System::ANY, System::ANY, System::ANY, 0x48, 0x8B, 0xC8, 0xE8, System::ANY, System::ANY, System::ANY, System::ANY, 0x83, 0x3D,
         System::ANY, System::ANY, System::ANY, System::ANY, 0x02, 0x74, 0x0C, 0x48, 0x8D, 0x8E, 0x18, 0xF0, 0x09, 0x00
      }};
      // clang-format on
      if (const std::vector<std::byte*> particle_mode_matches = System::ScanModuleForPattern(particle_mode_pattern); particle_mode_matches.size() == 1)
      {
         uint8_t* reader = reinterpret_cast<uint8_t*>(particle_mode_matches[0]);
         uint8_t* mode = reader + 6 + *reinterpret_cast<const int32_t*>(reader + 2);
         // The cmp's rel32 (one imm8 after it) must name the same int
         if (reader + 21 + *reinterpret_cast<const int32_t*>(reader + 16) == mode)
         {
            Mcp::RegisterInts({{"particle_resolution_mode", reinterpret_cast<int32_t*>(mode), 0, 2}});
         }
      }

      // Motion blur pass gate (bool byte, .data, static 1), checked every frame by the post driver (0x14090A38D) right before the motion
      // blur pass (0x140943DC0). mov edx, 2; mov rcx, r14; call ?; cmp [rip+?], r12b (gate); je +0x4D; lea rcx, [r14+0x949B0]
      // clang-format off
      constexpr std::array<System::BytePattern, 29> motion_blur_gate_pattern = {{
         0xBA, 0x02, 0x00, 0x00, 0x00, 0x49, 0x8B, 0xCE, 0xE8, System::ANY, System::ANY, System::ANY, System::ANY, 0x44, 0x38, 0x25,
         System::ANY, System::ANY, System::ANY, System::ANY, 0x74, 0x4D, 0x49, 0x8D, 0x8E, 0xB0, 0x49, 0x09, 0x00
      }};
      // clang-format on
      if (const std::vector<std::byte*> motion_blur_gate_matches = System::ScanModuleForPattern(motion_blur_gate_pattern); motion_blur_gate_matches.size() == 1)
      {
         uint8_t* reader = reinterpret_cast<uint8_t*>(motion_blur_gate_matches[0]);
         Mcp::RegisterToggles({{"motion_blur_enable", reinterpret_cast<bool*>(reader + 20 + *reinterpret_cast<const int32_t*>(reader + 16))}});
      }
   }
} // namespace
#endif

struct SaintsRowTheThirdRemasteredGameDeviceData final : public GameDeviceData
{
   // SMAA scratch at the swapchain size: the predication edge-ness (null if its creation failed)
   struct SMAAScratch
   {
      com_ptr<ID3D11UnorderedAccessView> predication_uav;
      com_ptr<ID3D11ShaderResourceView> predication_srv;
      UINT width = 0;
      UINT height = 0;
      uint32_t last_frame = 0; // FrameIndex of SMAA's last run, for "idle_release_frames"
   } smaa_scratch;
   // This frame's scene depth, from the ambient pass (reset every present)
   com_ptr<ID3D11ShaderResourceView> smaa_depth_srv;

   // XeGTAO scratch at the SSAO texture's size
   struct GTAOScratch
   {
      com_ptr<ID3D11UnorderedAccessView> depth_mip_uavs[5]; // R32F view space depth pyramid
      com_ptr<ID3D11ShaderResourceView> depth_mips_srv;
      com_ptr<ID3D11UnorderedAccessView> working_uavs[2]; // R8G8_UNORM AO + edges ping-pong
      com_ptr<ID3D11ShaderResourceView> working_srvs[2];
      // The AO history (only while it runs): R16G16_FLOAT (AO, view Z) ping-pong by frame parity, and the AMBIENT_PARAMS head of its last write
      struct History
      {
         com_ptr<ID3D11UnorderedAccessView> uavs[2];
         com_ptr<ID3D11ShaderResourceView> srvs[2];
         com_ptr<ID3D11Buffer> previous_ambient_params;
         com_ptr<ID3D11Buffer> weight_cb; // "LumaGTAOTemporal", dynamic
         uint32_t frame = 0;              // FrameIndex of the last write, into [frame & 1]: the history restarts unless it was the previous frame
      } history;
      UINT width = 0;
      UINT height = 0;
      uint32_t last_frame = 0; // FrameIndex of XeGTAO's last run, for "idle_release_frames"
   } gtao_scratch;
   // A UAV on the game's SSAO texture (it holds the resource, so its address can't be reused)
   com_ptr<ID3D11UnorderedAccessView> gtao_ssao_uav;
   // G-buffer RT3 (object motion vectors), the TAA dispatch's t3, for the AO history: it runs at the ambient, before the next TAA dispatch
   com_ptr<ID3D11ShaderResourceView> gtao_object_motion_srv;
   bool ssao_chain_ran_this_frame = false; // the game's SSAO is on (any level but Off)
   bool gtao_tried_this_frame = false;
   bool gtao_succeeded = false;         // on the last try: the vanilla chain is skipped while true
   bool temporal_aa_this_frame = false; // the game's TAA pass ran (vanilla, SR or SMAA T2x)

   // SR inputs converted from the game's TAA ones
   com_ptr<ID3D11Texture2D> sr_motion_vectors;
   com_ptr<ID3D11UnorderedAccessView> sr_motion_vectors_uav;
   com_ptr<ID3D11ShaderResourceView> sr_motion_vectors_srv; // SMAA T2x's velocity
   com_ptr<ID3D11Texture2D> sr_depth;
   com_ptr<ID3D11UnorderedAccessView> sr_depth_uav;
   uint32_t sr_inputs_last_frame = 0; // FrameIndex of the inputs' last use, for "idle_release_frames"
   // The last two TAA outputs SR drew into (so a game alternating two isn't "new" every frame), see OUT-4 in "DrawSRInPlaceOfTAA"
   com_ptr<ID3D11Resource> sr_outputs[2];
   // FSR's and Luma TAA's masks (see "reactive_slot"), at the TAA's size: "target" is what the blended draws wrote (x reactive,
   // y transparency & composition, max blended), cleared once the SR inputs CS turned it into the upscaler's two masks
   struct ReactiveMasks
   {
      TextureViews target;
      TextureViews reactive;
      TextureViews transparency;
   } reactive_masks;
   // The output (u0, compared only) of the last TAA dispatch SR or SMAA T2x replaced: the blended draws' target. The motion blur CS
   // (0x5A1FCB9F) then writes it, blurred, into the TAA's input (t0), and the TAA writes it back over it.
   ID3D11Resource* sr_scene_color = nullptr;
   bool reactive_window = false;        // From the frame's first ambient draw to its TAA dispatch
   bool reactive_window_opened = false; // This frame
   // The cached classification of the last blend state a candidate draw had bound (compared only)
   ID3D11BlendState* reactive_blend_state = nullptr;
   std::optional<MotionVectorPatch::ReactiveMode> reactive_blend_mode;
   // The game's pixel shaders with the mask output, by "MotionVectorPatch::ReactiveMode" and hash (null: unpatchable). Only the immediate
   // context draws (one render thread), so they need no lock.
   std::unordered_map<uint32_t, com_ptr<ID3D11PixelShader>> reactive_pixel_shaders[size_t(MotionVectorPatch::ReactiveMode::ADDITIVE_ONE) + 1];

   // SMAA T2x (see "DrawSMAAT2xOnScene"): the encoded scene SMAA reads, SMAA's frames, the resolve (encoded), a UAV on the scene it decodes
   // into (it holds the resource, so its address can't be reused), the jitter phase (-1 none) of the last frame whose TAA dispatch it
   // replaced, and the last frame it resolved
   TextureViews t2x_input;
   SMAAT2xFrames t2x_frames;
   TextureViews t2x_output;
   com_ptr<ID3D11UnorderedAccessView> t2x_scene_uav;
   int t2x_phase = -1;
   uint32_t t2x_mvs_frame = UINT32_MAX;
   uint32_t t2x_resolved_frame = UINT32_MAX;
};

class SaintsRowTheThirdRemastered final : public Game
{
   static SaintsRowTheThirdRemasteredGameDeviceData& GetGameDeviceData(DeviceData& device_data)
   {
      return *static_cast<SaintsRowTheThirdRemasteredGameDeviceData*>(device_data.game);
   }

public:
   void OnInit(bool async) override
   {
#if DEVELOPMENT
      // For the MCP "luma_dev_values" tool
      Mcp::RegisterToggles({{"fix_native_taa_jitter", &g_fix_native_taa_jitter}, {"smaa_enable", &g_smaa_enable}, {"smaa_predication", &g_smaa_predication},
         {"smaa_t2x", &g_smaa_t2x}, {"smaa_t2x_flip_phase", &g_smaa_t2x_flip_phase}, {"gtao_enable", &g_gtao_enable}, {"gtvbao_enable", &g_gtvbao_enable},
         { "sr_reactive_enable",
            &g_sr_reactive_enable }});
      Mcp::RegisterValues({{"gtao_final_value_power", &g_gtao_final_value_power, 0.3f, 4.5f}, {"gtvbao_final_value_power", &g_gtvbao_final_value_power, 0.3f, 4.5f},
         {"gtao_radius_override", &g_gtao_radius_override, 0.f, 5.f}, {"gtao_history_weight", &g_gtao_history_weight, 0.f, 0.98f}, {"sr_reactive_scale", &g_sr_reactive_scale, 0.f, 4.f}, {"sr_reactive_threshold", &g_sr_reactive_threshold, 0.f, 1.f},
         {"rcas_sharpness", &cb_luma_global_settings.GameSettings.RCASSharpness, 0.f, 1.f}, {"hide_ui", &cb_luma_global_settings.GameSettings.HideGameplayUI, 0.f, 1.f}});
      Mcp::RegisterInts({{"smaa_debug_view", &g_smaa_debug_view, 0, 2}, {"gtao_debug_view", &g_gtao_debug_view, 0, 4}, {"sr_mv_mode", &g_sr_mv_mode, 0, 3},
         {"mv_debug_view", &g_mv_debug_view, 0, 2}});
      // The last complete frame's, but the T2x phase mismatches (since load)
      Mcp::RegisterCounters({{"ssao.chain_ran", &g_ssao_chain_last_frame}, {"gtao.ran", &g_gtao_ran_last_frame}, {"gtao.history_ran", &g_gtao_history_ran_last_frame}, {"gtao.history_restart", &g_gtao_history_restart_last_frame},
         {"gtao.history_object_motion", &g_gtao_history_object_motion_last_frame}, {"gtvbao.fast_noise", &g_gtvbao_fast_noise_last_frame}, {"taa.ran", &g_taa_ran_last_frame},
         {"smaa.draws", &g_smaa_draws_last_frame}, {"smaa.t2x_resolves", &g_smaa_t2x_resolves_last_frame}, {"smaa.t2x_phase_mismatch", &g_smaa_t2x_phase_mismatches},
         {"video.draws", &g_video_draws_last_frame}, {"reactive.draws", &g_reactive_draws_last_frame}, {"reactive.depth_tested_skips", &g_reactive_depth_tested_skips_last_frame},
         { "reactive.unpatched",
            &g_reactive_unpatched_last_frame }});
      // "gtao.output" is the game's SSAO texture, which XeGTAO's last denoiser writes
      Mcp::RegisterTextures({MCP_GAME_TEXTURE("smaa.pred_mask", smaa_scratch.predication_srv),
         MCP_GAME_TEXTURE("smaa.t2x_input", t2x_input.srv),
         MCP_GAME_TEXTURE("smaa.t2x_output", t2x_output.srv),
         MCP_GAME_TEXTURE("gtao.depth_mips", gtao_scratch.depth_mips_srv),
         MCP_GAME_TEXTURE("gtao.working_0", gtao_scratch.working_srvs[0]),
         MCP_GAME_TEXTURE("gtao.working_1", gtao_scratch.working_srvs[1]),
         MCP_GAME_TEXTURE("gtao.history_0", gtao_scratch.history.srvs[0]),
         MCP_GAME_TEXTURE("gtao.history_1", gtao_scratch.history.srvs[1]),
         MCP_GAME_TEXTURE("gtao.object_motion", gtao_object_motion_srv),
         MCP_GAME_TEXTURE("gtao.output", gtao_ssao_uav),
         MCP_GAME_TEXTURE("sr.motion_vectors", sr_motion_vectors),
         MCP_GAME_TEXTURE("sr.depth", sr_depth),
         MCP_GAME_TEXTURE("sr.reactive_target", reactive_masks.target.texture),
         MCP_GAME_TEXTURE("sr.reactive", reactive_masks.reactive.texture),
         MCP_GAME_TEXTURE("sr.transparency", reactive_masks.transparency.texture)});
#endif
      std::vector<ShaderDefineData> game_shader_defines_data = {
         {"TONEMAP_TYPE", '1', true, false, "0 - Vanilla SDR\n1 - Luma HDR (Vanilla+)", 1},
         {"XE_GTAO_QUALITY", '3', true, false, "XeGTAO quality (slice count)\n0 - Low\n1 - Medium\n2 - High\n3 - Very High\n4 - Ultra", 4},
      };
      shader_defines_data.append_range(game_shader_defines_data);
      assert(shader_defines_data.size() < MAX_SHADER_DEFINES);

      // The tonemap CS writes display encoded (gamma 2.2) values into a float texture, compose copies them to the swapchain through a UNORM view
      GetShaderDefineData(POST_PROCESS_SPACE_TYPE_HASH).SetDefaultValue('0');
      GetShaderDefineData(VANILLA_ENCODING_TYPE_HASH).SetDefaultValue('1');
      GetShaderDefineData(GAMMA_CORRECTION_TYPE_HASH).SetDefaultValue('1');
      // The tonemap scales the scene by game / UI paper white so the GUI layer blended over it in gamma space by compose lands at UI paper white
      GetShaderDefineData(UI_DRAW_TYPE_HASH).SetDefaultValue('2');

      // The game binds cbuffers 0-4 and 6-10
      luma_settings_cbuffer_index = 13;
      luma_data_cbuffer_index = 12;

      // Manual paper-white sliders, not the OS reference level. Core gates the UI one on UI_DRAW_TYPE >= 1.
      use_os_reference_white_level = false;

      default_luma_global_game_settings.RCASSharpness = 0.f;
      default_luma_global_game_settings.Exposure = 1.f;
      default_luma_global_game_settings.Contrast = 1.f;
      default_luma_global_game_settings.Saturation = 1.f;
      default_luma_global_game_settings.HighlightsDesaturation = 0.f;
      default_luma_global_game_settings.ColorGradingIntensity = 1.f;
      default_luma_global_game_settings.BloomIntensity = 1.f;
      default_luma_global_game_settings.VignetteIntensity = 1.f;
      default_luma_global_game_settings.FilmGrainIntensity = 1.f;
      default_luma_global_game_settings.Dithering = 1.f;
      default_luma_global_game_settings.VideoAutoHDREnable = 1.f;
      default_luma_global_game_settings.VideoAutoHDRBoost = 0.5f;
      default_luma_global_game_settings.HideGameplayUI = 0.f;
      cb_luma_global_settings.GameSettings = default_luma_global_game_settings;

      native_shaders_definitions.emplace(smaa_predication_shader_hash, ShaderDefinition{"Luma_SRTTR_SMAAPredication", reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(gtao_prefilter_shader_hash, ShaderDefinition{"Luma_SRTTR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "prefilter_depths16x16_cs"});
      native_shaders_definitions.emplace(gtao_main_shader_hash, ShaderDefinition{"Luma_SRTTR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "main_pass_cs"});
      native_shaders_definitions.emplace(gtvbao_main_shader_hash, ShaderDefinition{"Luma_SRTTR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "gtvbao_main_pass_cs"});
      native_shaders_definitions.emplace(gtvbao_temporal_main_shader_hash, ShaderDefinition{"Luma_SRTTR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "gtvbao_main_pass_cs", {{"GTVBAO_SLICE_COUNT", "1.0"}, {"GTVBAO_FAST_NOISE", "1"}}});
      native_shaders_definitions.emplace(gtao_denoise_1_shader_hash, ShaderDefinition{"Luma_SRTTR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "0"}}});
      native_shaders_definitions.emplace(gtao_denoise_2_shader_hash, ShaderDefinition{"Luma_SRTTR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "denoise_pass_cs", {{"XE_GTAO_FINAL_APPLY", "1"}}});
      native_shaders_definitions.emplace(gtao_temporal_shader_hash, ShaderDefinition{"Luma_SRTTR_XeGTAO", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "temporal_pass_cs"});
      native_shaders_definitions.emplace(sr_inputs_shader_hash, ShaderDefinition{"Luma_SRTTR_SRInputs", reshade::api::pipeline_subobject_type::compute_shader});
      native_shaders_definitions.emplace(smaa_t2x_weight_shader_hash, ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_blending_weight_calculation_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(smaa_t2x_blend_shader_hash, ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_neighborhood_blending_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(smaa_t2x_resolve_shader_hash, ShaderDefinition{"Luma_SMAA_impl", reshade::api::pipeline_subobject_type::pixel_shader, nullptr, "smaa_resolve_ps", {{"SMAA_T2X", "1"}}});
      native_shaders_definitions.emplace(smaa_t2x_encode_shader_hash, ShaderDefinition{"Luma_SRTTR_SMAAT2xScene", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "encode_cs"});
      native_shaders_definitions.emplace(smaa_t2x_decode_shader_hash, ShaderDefinition{"Luma_SRTTR_SMAAT2xScene", reshade::api::pipeline_subobject_type::compute_shader, nullptr, "decode_cs"});
      sr_game_tooltip = "Requires \"Anti-Aliasing\" set to \"TAA\" in the game's display settings.\n";
   }

   // SMAA from "color_srv" (gamma: the tonemap output, or T2x's encoded scene) into "rtv", predicated by the ambient's scene depth when possible; with "t2x" SMAA T2x's
   // passes for the jitter phase's "subsample_indices". False, with nothing drawn, unless both are at the swapchain size. The caller holds
   // "s_mutex_shader_objects" through it (so a shader reload cannot release them mid-use; "DrawSMAA" looks its shaders up with "at") and
   // checked "HasSMAAShaders".
   bool DrawSMAAWithPredication(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data,
      ID3D11ShaderResourceView* color_srv, ID3D11RenderTargetView* rtv, const SMAAT2xPasses* t2x = nullptr, float subsample_indices = 0.f)
   {
      // SMAA's metrics are the swapchain's (the Luma settings), so its input and target must match it
      const uint2 size = GetViewTextureSize(color_srv);
      const uint2 swapchain_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
      if (size != GetViewTextureSize(rtv) || size != swapchain_size || size.x == 0 || size.y == 0)
         return false;

      auto& game_device_data = GetGameDeviceData(device_data);
      auto& scratch = game_device_data.smaa_scratch;
      if (scratch.width != size.x || scratch.height != size.y)
      {
         scratch = {};
         const D3D11_TEXTURE2D_DESC desc = {.Width = size.x, .Height = size.y, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16_FLOAT, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
         // Without it SMAA simply runs unpredicated
         CreateTextureWithViews(native_device, desc, std::addressof(scratch.predication_uav), std::addressof(scratch.predication_srv));
         scratch.width = size.x;
         scratch.height = size.y;
      }

      // Predication depth: the ambient pass' R24 scene depth at SMAA's size. Anything else falls back to plain ULTRA.
      const bool predication_available = g_smaa_predication && scratch.predication_uav && HasShaders(device_data.native_compute_shaders, smaa_predication_shader_hash);
      com_ptr<ID3D11ShaderResourceView> depth_srv = (predication_available ? game_device_data.smaa_depth_srv : nullptr);
      if (depth_srv)
      {
         D3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc;
         depth_srv->GetDesc(&depth_srv_desc);
         if (depth_srv_desc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS || depth_srv_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D || GetViewTextureSize(depth_srv.get()) != size)
         {
            depth_srv = nullptr;
         }
      }
      ID3D11ShaderResourceView* const predication_srv = (depth_srv ? scratch.predication_srv.get() : nullptr);

      if (depth_srv)
      {
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         // Unbind the render targets: were the depth still bound as the DSV, D3D11 would silently null its SRV in the predication pass
         com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
         com_ptr<ID3D11DepthStencilView> dsv;
         native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
         native_device_context->OMSetRenderTargets(0, nullptr, nullptr);

         ID3D11UnorderedAccessView* const predication_uav = scratch.predication_uav.get();
         ID3D11ShaderResourceView* const raw_depth_srv = depth_srv.get();
         native_device_context->CSSetUnorderedAccessViews(0, 1, &predication_uav, nullptr);
         native_device_context->CSSetShaderResources(0, 1, &raw_depth_srv);
         native_device_context->CSSetShader(device_data.native_compute_shaders.at(smaa_predication_shader_hash).get(), nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);

         native_device_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, reinterpret_cast<ID3D11RenderTargetView* const*>(&rtvs[0]), dsv.get());
         compute_state.Restore(native_device_context);
      }

      // The SMAA shaders read the target size from the Luma settings and the predication scale and T2x's subsample indices from the Luma
      // data, in both stages
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
      SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::vertex | reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData, 0, 0, (depth_srv ? 2.f : 1.f), subsample_indices);
      // The neighborhood blend reads the gamma input too and filters it in linear light itself ("SMAA_NEIGHBORHOOD_GAMMA_IN_LINEAR")
      DrawSMAA(native_device, native_device_context, device_data, rtv, color_srv, color_srv, predication_srv, nullptr, t2x);
      scratch.last_frame = cb_luma_global_settings.FrameIndex;

#if DEVELOPMENT
      ID3D11ShaderResourceView* const edges_srv = device_data.managed_resources.shader_resource_views["smaa_edge_detection"_h].get();
      // Calibration aid: SMAA's edges (red = horizontal, green = vertical) or the predication edge-ness (red) replace the frame
      ID3D11ShaderResourceView* const debug_srv = (g_smaa_debug_view == 1 ? edges_srv : (g_smaa_debug_view == 2 ? predication_srv : nullptr));
      if (debug_srv && HasShaders(device_data.native_vertex_shaders, "Copy VS"_h) && HasShaders(device_data.native_pixel_shaders, "Copy PS"_h))
      {
         DrawStateStack<DrawStateStackType::FullGraphics> debug_state;
         debug_state.Cache(native_device_context, device_data.uav_max_count);
         DrawCustomPixelShader(native_device_context, device_data.default_depth_stencil_state.get(), device_data.default_blend_state.get(), nullptr, device_data.native_vertex_shaders.at("Copy VS"_h).get(), device_data.native_pixel_shaders.at("Copy PS"_h).get(), debug_srv, rtv, size.x, size.y, false);
         debug_state.Restore(native_device_context);
      }
#endif
      return true;
   }

   // SMAA in place of the FXAA draw: it reads FXAA's input (t0) and writes FXAA's render target. Returns false, and FXAA draws, when an input,
   // a shader or the scratch is missing.
   bool DrawSMAAInPlaceOfFXAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, bool* updated_cbuffers)
   {
      com_ptr<ID3D11RenderTargetView> rtv;
      native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
      com_ptr<ID3D11ShaderResourceView> color_srv;
      native_device_context->PSGetShaderResources(0, 1, &color_srv);
      if (!rtv || !color_srv)
         return false;
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!HasSMAAShaders(device_data) || !DrawSMAAWithPredication(native_device, native_device_context, cmd_list_data, device_data, color_srv.get(), rtv.get()))
         return false;
      *updated_cbuffers = true;
      return true;
   }

   // SMAA T2x in place of the game's TAA, on the scene right before the first of the bloom prefilter and the tonemap reads it (both in
   // the state of that dispatch: "scene_slot" and "luminance_slot" are its scene and luminance buffer SRVs, cb10 HDR_PARAMS): the scene
   // encoded for SMAA (exposed, compressed, gamma), SMAA into this frame's T2x target, the resolve with the previous one, then the decode
   // over the scene. The bloom threshold then sees an antialiased frame, as after the game's TAA. Only in a frame whose TAA dispatch wrote
   // the motion vectors and copied the TAA input over its output (see "DrawSRInPlaceOfTAA"); in any other the vanilla TAA ran and this
   // doesn't (SMAA-T2X-5). Without T2x's frames this frame gets SMAA 1x instead.
   void DrawSMAAT2xOnScene(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, UINT scene_slot, UINT luminance_slot)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.t2x_resolved_frame = cb_luma_global_settings.FrameIndex;
      com_ptr<ID3D11ShaderResourceView> scene_srv;
      native_device_context->CSGetShaderResources(scene_slot, 1, &scene_srv);
      com_ptr<ID3D11ShaderResourceView> luminance_srv;
      native_device_context->CSGetShaderResources(luminance_slot, 1, &luminance_srv);
      ID3D11ShaderResourceView* const velocity_srv = game_device_data.sr_motion_vectors_srv.get();
      const uint2 size = GetViewTextureSize(scene_srv.get());
      if (!scene_srv || !luminance_srv || !velocity_srv || size != GetViewTextureSize(velocity_srv))
         return;
      com_ptr<ID3D11Resource> scene;
      scene_srv->GetResource(&scene);
      com_ptr<ID3D11Resource> uav_scene;
      if (game_device_data.t2x_scene_uav)
      {
         game_device_data.t2x_scene_uav->GetResource(&uav_scene);
      }
      if (uav_scene != scene)
      {
         game_device_data.t2x_scene_uav = nullptr;
         if (FAILED(native_device->CreateUnorderedAccessView(scene.get(), nullptr, &game_device_data.t2x_scene_uav)))
            return;
      }
      const auto ensure_texture = [&](TextureViews* views, UINT bind_flags)
      {
         if (GetViewTextureSize(views->srv.get()) == size)
            return true;
         *views = {};
         const D3D11_TEXTURE2D_DESC desc = {.Width = size.x, .Height = size.y, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16B16A16_FLOAT, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | bind_flags};
         return CreateTextureWithViews(native_device, desc, (bind_flags & D3D11_BIND_UNORDERED_ACCESS) ? std::addressof(views->uav) : nullptr, std::addressof(views->srv), nullptr, (bind_flags & D3D11_BIND_RENDER_TARGET) ? std::addressof(views->rtv) : nullptr);
      };
      if (!ensure_texture(&game_device_data.t2x_input, D3D11_BIND_UNORDERED_ACCESS) || !ensure_texture(&game_device_data.t2x_output, D3D11_BIND_RENDER_TARGET))
         return;

      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!HasSMAAT2xShaders(device_data))
         return;
      ID3D11VertexShader* const copy_vs = device_data.native_vertex_shaders.at("Copy VS"_h).get();
      ID3D11PixelShader* const resolve_ps = device_data.native_pixel_shaders.at(smaa_t2x_resolve_shader_hash).get();
      const SMAAT2xPasses t2x_passes = {.blending_weight_calculation_ps = device_data.native_pixel_shaders.at(smaa_t2x_weight_shader_hash).get(), .neighborhood_blending_ps = device_data.native_pixel_shaders.at(smaa_t2x_blend_shader_hash).get(), .velocity = velocity_srv};
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      bool history = game_device_data.t2x_frames.HasHistory(frame_index);
      // SMAA 1x into the output when the frames can't be created
      const bool t2x = game_device_data.t2x_frames.Ensure(native_device, size, &history);

      DrawStateStack<DrawStateStackType::Compute> compute_state;
      compute_state.Cache(native_device_context, device_data.uav_max_count);
      // The dispatch's cb10 stays bound: t0 the luminance buffer, t1 the scene (encode) or the resolve (decode), t2 the encoded scene (decode)
      const auto dispatch = [&](uint32_t shader_hash, ID3D11ShaderResourceView* source_srv, ID3D11ShaderResourceView* encoded_srv, ID3D11UnorderedAccessView* output_uav)
      {
         ID3D11UnorderedAccessView* const null_uav = nullptr;
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
         ID3D11ShaderResourceView* const srvs[3] = {luminance_srv.get(), source_srv, encoded_srv};
         native_device_context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
         native_device_context->CSSetUnorderedAccessViews(0, 1, &output_uav, nullptr);
         native_device_context->CSSetShader(device_data.native_compute_shaders.at(shader_hash).get(), nullptr, 0);
         native_device_context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
         ID3D11ShaderResourceView* const null_srvs[ARRAYSIZE(srvs)] = {};
         native_device_context->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);
         native_device_context->CSSetShaderResources(0, ARRAYSIZE(null_srvs), null_srvs);
      };
      // Unbind the prefilter's or the tonemap's own SRVs and UAVs, the scene among them, so none aliases what is bound next
      std::vector<ID3D11UnorderedAccessView*> null_uavs(device_data.uav_max_count, nullptr);
      native_device_context->CSSetUnorderedAccessViews(0, UINT(null_uavs.size()), null_uavs.data(), nullptr);
      ID3D11ShaderResourceView* const null_srvs[D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT] = {};
      native_device_context->CSSetShaderResources(0, ARRAYSIZE(null_srvs), null_srvs);
      dispatch(smaa_t2x_encode_shader_hash, scene_srv.get(), nullptr, game_device_data.t2x_input.uav.get());

      DrawStateStack<DrawStateStackType::FullGraphics> draw_state;
      draw_state.Cache(native_device_context, device_data.uav_max_count);
      ID3D11RenderTargetView* const smaa_rtv = (t2x ? game_device_data.t2x_frames.rtvs[frame_index & 1].get() : game_device_data.t2x_output.rtv.get());
      const bool drawn = DrawSMAAWithPredication(native_device, native_device_context, cmd_list_data, device_data, game_device_data.t2x_input.srv.get(), smaa_rtv, (t2x ? &t2x_passes : nullptr), SMAAT2xFrames::SubsampleIndices(t2x ? game_device_data.t2x_phase : -1));
      if (drawn && t2x)
      {
         // The Luma settings (SMAA's metrics) are still bound
         game_device_data.t2x_frames.Resolve(native_device_context, device_data, copy_vs, resolve_ps, velocity_srv, game_device_data.t2x_output.rtv.get(), size, device_data.default_blend_state.get(), history, frame_index);
#if DEVELOPMENT
         g_smaa_t2x_resolves_this_frame++;
#endif
      }
      draw_state.Restore(native_device_context);

      if (drawn)
      {
         dispatch(smaa_t2x_decode_shader_hash, game_device_data.t2x_output.srv.get(), game_device_data.t2x_input.srv.get(), game_device_data.t2x_scene_uav.get());
      }
      compute_state.Restore(native_device_context);
   }

   // XeGTAO right before the ambient draw, on its inputs (t0 depth, t1 view space normals, cb10 AMBIENT_PARAMS for this frame's projection):
   // prefilter, main pass and two denoisers, the last one writing the ambient's t2 (the game's SSAO texture) through a UAV. Returns false,
   // and the SSAO keeps its previous content, when an input, a shader or the scratch is missing.
   bool RunXeGTAO(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, bool* updated_cbuffers)
   {
      // Held through the dispatches so a shader reload cannot release them mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      const auto& shaders = device_data.native_compute_shaders;
      if (!HasXeGTAOShaders(device_data))
         return false;
      // GT-VBAO falls back to XeGTAO's main pass when its shader is missing
      const bool gtvbao = g_gtvbao_enable && HasShaders(shaders, gtvbao_main_shader_hash);

      com_ptr<ID3D11DeviceContext1> native_device_context1;
      if (FAILED(native_device_context->QueryInterface(&native_device_context1)))
         return false;
      com_ptr<ID3D11ShaderResourceView> srvs[3]; // depth, normals, SSAO
      native_device_context->PSGetShaderResources(0, 3, &srvs[0]);
      com_ptr<ID3D11Buffer> ambient_params;
      UINT ambient_params_first = 0, ambient_params_count = 0;
      native_device_context1->PSGetConstantBuffers1(ambient_params_cb_slot, 1, &ambient_params, &ambient_params_first, &ambient_params_count);
      if (!srvs[0] || !srvs[1] || !srvs[2] || !ambient_params)
         return false;
      D3D11_SHADER_RESOURCE_VIEW_DESC depth_srv_desc;
      srvs[0]->GetDesc(&depth_srv_desc);
      com_ptr<ID3D11Resource> ssao_texture;
      srvs[2]->GetResource(&ssao_texture);
      const uint2 depth_size = GetViewTextureSize(srvs[0].get());
      const uint2 normals_size = GetViewTextureSize(srvs[1].get());
      const uint2 ssao_size = GetViewTextureSize(srvs[2].get());
      const UINT width = ssao_size.x;
      const UINT height = ssao_size.y;
      if (depth_srv_desc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS || width == 0 || height == 0 || depth_size != ssao_size || normals_size != ssao_size)
         return false;

      auto& game_device_data = GetGameDeviceData(device_data);
      auto& scratch = game_device_data.gtao_scratch;
      if (scratch.width != width || scratch.height != height)
      {
         scratch = {};
         // MipLevels = XE_GTAO_DEPTH_MIP_LEVELS
         D3D11_TEXTURE2D_DESC desc = {.Width = width, .Height = height, .MipLevels = UINT(ARRAYSIZE(scratch.depth_mip_uavs)), .ArraySize = 1, .Format = DXGI_FORMAT_R32_FLOAT, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
         com_ptr<ID3D11Texture2D> depth_mips_texture;
         bool ok = SUCCEEDED(native_device->CreateTexture2D(&desc, nullptr, &depth_mips_texture)) && SUCCEEDED(native_device->CreateShaderResourceView(depth_mips_texture.get(), nullptr, &scratch.depth_mips_srv));
         D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
         uav_desc.Format = desc.Format;
         uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
         for (UINT mip = 0; ok && mip < desc.MipLevels; mip++)
         {
            uav_desc.Texture2D.MipSlice = mip;
            ok = SUCCEEDED(native_device->CreateUnorderedAccessView(depth_mips_texture.get(), &uav_desc, &scratch.depth_mip_uavs[mip]));
         }
         desc.MipLevels = 1;
         desc.Format = DXGI_FORMAT_R8G8_UNORM;
         for (int i = 0; ok && i < 2; i++)
         {
            ok = CreateTextureWithViews(native_device, desc, std::addressof(scratch.working_uavs[i]), std::addressof(scratch.working_srvs[i]));
         }
         if (!ok)
         {
            scratch = {};
            return false;
         }
         scratch.width = width;
         scratch.height = height;
      }
      scratch.last_frame = cb_luma_global_settings.FrameIndex; // In use, even if this run fails below
      // The vanilla final upsample writes the SSAO texture as a UAV, so it has the bind flag
      com_ptr<ID3D11Resource> uav_texture;
      if (game_device_data.gtao_ssao_uav)
      {
         game_device_data.gtao_ssao_uav->GetResource(&uav_texture);
      }
      if (uav_texture != ssao_texture)
      {
         game_device_data.gtao_ssao_uav = nullptr;
         D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc = {};
         uav_desc.Format = DXGI_FORMAT_R8_UNORM;
         uav_desc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
         if (FAILED(native_device->CreateUnorderedAccessView(ssao_texture.get(), &uav_desc, &game_device_data.gtao_ssao_uav)))
            return false;
      }

      // The noise pattern cycles only when a temporal AA accumulated last frame (the ambient runs before this frame's TAA), otherwise it would boil.
      // SMAA T2x's two frame blend counts as none (SMAA-T2X-7). The history runs with it, and needs AMBIENT_PARAMS' head in the bound range.
      const bool noise_cycles = device_data.taa_detected && !IsSMAAT2xActive(device_data);
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      const UINT ambient_params_offset = ambient_params_first * 16;
      bool run_history = noise_cycles && g_gtao_history_weight > 0.f && HasShaders(shaders, gtao_temporal_shader_hash);
      if (run_history)
      {
         D3D11_BUFFER_DESC ambient_params_desc;
         ambient_params->GetDesc(&ambient_params_desc);
         run_history = ambient_params_offset + ambient_params_history_bytes <= ambient_params_desc.ByteWidth;
      }
      auto& history = scratch.history;
      if (run_history && !history.previous_ambient_params)
      {
         const D3D11_TEXTURE2D_DESC desc = {.Width = width, .Height = height, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R16G16_FLOAT, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
         for (int i = 0; run_history && i < 2; i++)
         {
            run_history = CreateTextureWithViews(native_device, desc, std::addressof(history.uavs[i]), std::addressof(history.srvs[i]));
         }
         const D3D11_BUFFER_DESC buffer_desc = {.ByteWidth = ambient_params_history_bytes, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_CONSTANT_BUFFER};
         run_history = run_history && SUCCEEDED(native_device->CreateBuffer(&buffer_desc, nullptr, &history.previous_ambient_params));
         history.frame = frame_index; // Nothing written yet
      }
      if (run_history)
      {
         // Restarted after a gap, and with the upscaler's own history (SR reset, OUT-4). Without SR "force_reset_sr" is always set.
         const bool history_valid = history.frame + 1 == frame_index && !(halton_jitter_mode_applied && device_data.force_reset_sr);
         const float temporal_constants[4] = {(history_valid ? g_gtao_history_weight : 0.f)};
         run_history = PatchedDraws::WriteDynamicConstants(native_device, native_device_context, std::addressof(history.weight_cb), temporal_constants, sizeof(temporal_constants));
#if DEVELOPMENT
         g_gtao_history_restart_this_frame = run_history && !history_valid;
#endif
      }
      // Released while unused (the in-game TAA off, SMAA T2x), or after a failed creation
      if (!run_history)
      {
         history = {};
      }
      // GT-VBAO takes 1 slice under the history, with Core's FAST noise at t4
      uint32_t main_shader_hash = (gtvbao ? gtvbao_main_shader_hash : gtao_main_shader_hash);
      ID3D11ShaderResourceView* fast_noise_srv = nullptr;
      if (const auto it = device_data.managed_resources.shader_resource_views.find("FAST Noise"_h); gtvbao && run_history && HasShaders(shaders, gtvbao_temporal_main_shader_hash) && it != device_data.managed_resources.shader_resource_views.end())
      {
         main_shader_hash = gtvbao_temporal_main_shader_hash;
         fast_noise_srv = it->second.get();
#if DEVELOPMENT
         g_gtvbao_fast_noise_this_frame = 1;
#endif
      }
      // Null without the TAA's last t3 at this size: the history then follows the camera everywhere
      ID3D11ShaderResourceView* object_motion_srv = game_device_data.gtao_object_motion_srv.get();
      if (object_motion_srv && GetViewTextureSize(object_motion_srv) != ssao_size)
      {
         object_motion_srv = nullptr;
      }

      {
         DrawStateStack<DrawStateStackType::Compute> compute_state;
         compute_state.Cache(native_device_context, device_data.uav_max_count);
         ID3D11Buffer* const ambient_params_cb = ambient_params.get();
         native_device_context1->CSSetConstantBuffers1(ambient_params_cb_slot, 1, &ambient_params_cb, &ambient_params_first, &ambient_params_count);
         const uint32_t noise_index = (noise_cycles ? (cb_luma_global_settings.FrameIndex % 64) : 0);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, noise_index, uint32_t(g_gtao_debug_view), (gtvbao ? g_gtvbao_final_value_power : g_gtao_final_value_power), g_gtao_radius_override);
         *updated_cbuffers = true;
         ID3D11SamplerState* const point_sampler = device_data.sampler_state_point.get();
         native_device_context->CSSetSamplers(0, 1, &point_sampler);

         // Each pass binds its destination UAV before its source SRVs: D3D11 otherwise nulls an SRV that still aliases the previous pass's bound UAV
         ID3D11ShaderResourceView* const null_srvs[5] = {};
         ID3D11UnorderedAccessView* const null_uavs[ARRAYSIZE(scratch.depth_mip_uavs)] = {};
         const auto pass = [&](uint32_t shader_name_hash, UINT uav_count, ID3D11UnorderedAccessView* const* uavs, ID3D11ShaderResourceView* const(&pass_srvs)[5], UINT groups_x, UINT groups_y)
         {
            native_device_context->CSSetShaderResources(0, 5, null_srvs);
            native_device_context->CSSetUnorderedAccessViews(0, uav_count, uavs, nullptr);
            native_device_context->CSSetShaderResources(0, 5, pass_srvs);
            native_device_context->CSSetShader(shaders.at(shader_name_hash).get(), nullptr, 0);
            native_device_context->Dispatch(groups_x, groups_y, 1);
            native_device_context->CSSetUnorderedAccessViews(0, uav_count, null_uavs, nullptr);
         };
         ID3D11UnorderedAccessView* const mip_uavs[] = {scratch.depth_mip_uavs[0].get(), scratch.depth_mip_uavs[1].get(), scratch.depth_mip_uavs[2].get(), scratch.depth_mip_uavs[3].get(), scratch.depth_mip_uavs[4].get()};
         ID3D11UnorderedAccessView* const working_uavs[] = {scratch.working_uavs[0].get(), scratch.working_uavs[1].get()};
         ID3D11UnorderedAccessView* const ssao_uav = game_device_data.gtao_ssao_uav.get();
         pass(gtao_prefilter_shader_hash, ARRAYSIZE(mip_uavs), mip_uavs, {srvs[0].get(), nullptr}, (width + 15) / 16, (height + 15) / 16);
         pass(main_shader_hash, 1, &working_uavs[0], {scratch.depth_mips_srv.get(), srvs[1].get(), nullptr, nullptr, fast_noise_srv}, (width + 7) / 8, (height + 7) / 8);
         int denoise_source = 0;
         if (run_history)
         {
            const uint32_t write_slot = frame_index & 1u;
            ID3D11Buffer* const previous_ambient_params = history.previous_ambient_params.get();
            ID3D11Buffer* const weight_cb = history.weight_cb.get();
            native_device_context->CSSetConstantBuffers(previous_ambient_params_cb_slot, 1, &previous_ambient_params);
            native_device_context->CSSetConstantBuffers(gtao_temporal_cb_slot, 1, &weight_cb);
            ID3D11UnorderedAccessView* const temporal_uavs[] = {working_uavs[1], history.uavs[write_slot].get()};
            pass(gtao_temporal_shader_hash, ARRAYSIZE(temporal_uavs), temporal_uavs, {scratch.working_srvs[0].get(), history.srvs[write_slot ^ 1u].get(), object_motion_srv, srvs[0].get()}, (width + 7) / 8, (height + 7) / 8);
            // This frame's camera becomes the next history's previous one (the copy waits for the dispatch that read the buffer)
            const D3D11_BOX ambient_params_box = {.left = ambient_params_offset, .top = 0, .front = 0, .right = ambient_params_offset + ambient_params_history_bytes, .bottom = 1, .back = 1};
            native_device_context->CopySubresourceRegion(previous_ambient_params, 0, 0, 0, 0, ambient_params.get(), 0, &ambient_params_box);
            history.frame = frame_index;
            denoise_source = 1;
#if DEVELOPMENT
            g_gtao_history_ran_this_frame = 1;
            g_gtao_history_object_motion_this_frame = (object_motion_srv != nullptr);
            QueueInjectedPassTrace(native_device_context, "Luma XeGTAO History", history.uavs[write_slot].get());
#endif
         }
         // XeGTAO denoises once under the history, as Intel's XeGTAO.h advises with TAA; GT-VBAO keeps both, its bitmask noise is coarser
         if (!run_history || gtvbao)
         {
            pass(gtao_denoise_1_shader_hash, 1, &working_uavs[denoise_source ^ 1], {scratch.working_srvs[denoise_source].get(), nullptr}, (width + 15) / 16, (height + 7) / 8);
            denoise_source ^= 1;
         }
         pass(gtao_denoise_2_shader_hash, 1, &ssao_uav, {scratch.working_srvs[denoise_source].get(), nullptr}, (width + 15) / 16, (height + 7) / 8);
#if DEVELOPMENT
         QueueInjectedPassTrace(native_device_context, (gtvbao ? "Luma GT-VBAO" : "Luma XeGTAO"), ssao_uav);
#endif
         compute_state.Restore(native_device_context);
      }

      // Binding the SSAO as a UAV unbound it from the ambient's t2
      ID3D11ShaderResourceView* const ambient_srvs[] = {srvs[0].get(), srvs[1].get(), srvs[2].get()};
      native_device_context->PSSetShaderResources(0, ARRAYSIZE(ambient_srvs), ambient_srvs);
      return true;
   }

   // FSR and Luma TAA read the masks (DLSS's current presets and XeSS ignore them). "halton_jitter_mode_applied": SR is active this frame.
   static bool IsReactiveMaskUsed(const DeviceData& device_data)
   {
      return g_sr_reactive_enable && halton_jitter_mode_applied && (device_data.sr_type == SR::Type::FSR || device_data.sr_type == SR::Type::LumaTAA);
   }

   // The game's pixel shader with Core's mask output for "mode", patched from Core's bytecode copy on first use (null if it can't be)
   static ID3D11PixelShader* GetReactivePixelShader(ID3D11Device* native_device, DeviceData& device_data, uint32_t hash, reshade::api::pipeline pipeline, MotionVectorPatch::ReactiveMode mode)
   {
      auto& shaders = GetGameDeviceData(device_data).reactive_pixel_shaders[size_t(mode)];
      if (const auto it = shaders.find(hash); it != shaders.end())
         return it->second.get();
      std::vector<uint8_t> patched;
      std::string error = "no bytecode";
      {
         const std::shared_lock lock(s_mutex_generic);
         if (const auto it = device_data.pipeline_cache_by_pipeline_handle.find(pipeline.handle); it != device_data.pipeline_cache_by_pipeline_handle.end() && it->second->subobjects_cache)
         {
            const auto* desc = static_cast<const reshade::api::shader_desc*>(it->second->subobjects_cache[0].data);
            patched = MotionVectorPatch::PatchPixelShaderReactive(static_cast<const uint8_t*>(desc->code), desc->code_size, reactive_layout, reactive_slot, mode, &error);
         }
      }
      com_ptr<ID3D11PixelShader> shader;
      if (!patched.empty())
      {
         if (const HRESULT hr = native_device->CreatePixelShader(patched.data(), patched.size(), nullptr, &shader); FAILED(hr))
         {
            error = std::format("create 0x{:08X}", uint32_t(hr));
         }
      }
#if DEVELOPMENT
      if (!shader)
      {
         reshade::log::message(reshade::log::level::warning, std::format("[SRTTR Reactive] PS 0x{:08X} mode {} unpatched: {}", hash, int(mode), error).c_str());
      }
#endif
      return (shaders[hash] = shader).get();
   }

   // A blended draw into the scene color within the reactive window (see "reactive_slot") with its mask: the pixel shader's patched version
   // and the mask target at "reactive_slot", put back after the draw. False (the game's draw goes on as is) for any other draw.
   bool DrawWithReactiveMask(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, const std::function<void()>& draw)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if (!game_device_data.sr_scene_color || !game_device_data.reactive_masks.target.rtv || cmd_list_data.pipeline_state_original_pixel_shader.handle == 0)
         return false;
      // The blend state first: one query sends the opaque draws back.
      // ALPHA (SRC_ALPHA / INV_SRC_ALPHA: reactive and transparency & composition), ADDITIVE (SRC_ALPHA / ONE: reactive), PREMULTIPLIED
      // (ONE / INV_SRC_ALPHA: glows whose alpha goes to 0 while their color still adds, reactive from the color too). Anything else
      // (opaque, ONE / ONE lights, no color written) gets no mask.
      com_ptr<ID3D11BlendState> blend_state;
      native_device_context->OMGetBlendState(&blend_state, nullptr, nullptr);
      if (blend_state.get() != game_device_data.reactive_blend_state)
      {
         D3D11_BLEND_DESC blend_desc = CD3D11_BLEND_DESC(D3D11_DEFAULT);
         if (blend_state)
         {
            blend_state->GetDesc(&blend_desc);
         }
         const D3D11_RENDER_TARGET_BLEND_DESC& rt0_blend = blend_desc.RenderTarget[0];
         game_device_data.reactive_blend_mode.reset();
         if (rt0_blend.RenderTargetWriteMask != 0 && rt0_blend.BlendEnable && rt0_blend.BlendOp == D3D11_BLEND_OP_ADD)
         {
            if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
            {
               game_device_data.reactive_blend_mode = MotionVectorPatch::ReactiveMode::ALPHA;
            }
            else if (rt0_blend.SrcBlend == D3D11_BLEND_SRC_ALPHA && rt0_blend.DestBlend == D3D11_BLEND_ONE)
            {
               game_device_data.reactive_blend_mode = MotionVectorPatch::ReactiveMode::ADDITIVE;
            }
            else if (rt0_blend.SrcBlend == D3D11_BLEND_ONE && rt0_blend.DestBlend == D3D11_BLEND_INV_SRC_ALPHA)
            {
               game_device_data.reactive_blend_mode = MotionVectorPatch::ReactiveMode::PREMULTIPLIED;
            }
         }
         game_device_data.reactive_blend_state = blend_state.get();
      }
      if (!game_device_data.reactive_blend_mode)
         return false;
      // The scene color alone
      com_ptr<ID3D11RenderTargetView> rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT];
      com_ptr<ID3D11DepthStencilView> dsv;
      native_device_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, &rtvs[0], &dsv);
      if (!rtvs[0] || std::any_of(std::begin(rtvs) + 1, std::end(rtvs), [](const auto& rtv)
                         { return rtv != nullptr; }))
         return false;
      com_ptr<ID3D11Resource> color;
      rtvs[0]->GetResource(&color);
      if (color.get() != game_device_data.sr_scene_color)
         return false;
      // Depth tested draws are world meshes (neon signs, glass, coronas, decals) on the geometry behind them, whose motion vectors are
      // right: a mask would strip their antialiasing (thin neon tubes shake). The particles draw at half resolution and reach the scene
      // through an upsample without depth (PS 0x91B8DA8D, premultiplied), which keeps the mask.
      com_ptr<ID3D11DepthStencilState> depth_stencil_state;
      native_device_context->OMGetDepthStencilState(&depth_stencil_state, nullptr);
      D3D11_DEPTH_STENCIL_DESC depth_stencil_desc = CD3D11_DEPTH_STENCIL_DESC(D3D11_DEFAULT);
      if (depth_stencil_state)
      {
         depth_stencil_state->GetDesc(&depth_stencil_desc);
      }
      if (dsv && depth_stencil_desc.DepthEnable)
      {
#if DEVELOPMENT
         g_reactive_depth_tested_skips_this_frame++;
#endif
         return false;
      }
      if (GetViewTextureSize(rtvs[0].get()) != GetViewTextureSize(game_device_data.reactive_masks.target.rtv.get()))
         return false;
      ID3D11PixelShader* const pixel_shader = GetReactivePixelShader(native_device, device_data, original_shader_hashes.pixel_shaders[0], cmd_list_data.pipeline_state_original_pixel_shader, *game_device_data.reactive_blend_mode);
      if (!pixel_shader)
      {
#if DEVELOPMENT
         g_reactive_unpatched_this_frame++;
#endif
         return false;
      }

      com_ptr<ID3D11PixelShader> game_pixel_shader;
      native_device_context->PSGetShader(&game_pixel_shader, nullptr, nullptr);
      ID3D11RenderTargetView* targets[reactive_slot + 1] = {rtvs[0].get()};
      targets[reactive_slot] = game_device_data.reactive_masks.target.rtv.get();
      native_device_context->PSSetShader(pixel_shader, nullptr, 0);
      native_device_context->OMSetRenderTargets(reactive_slot + 1, targets, dsv.get());
      draw();
      native_device_context->OMSetRenderTargets(1, targets, dsv.get());
      native_device_context->PSSetShader(game_pixel_shader.get(), nullptr, 0);
#if DEVELOPMENT
      g_reactive_draws_this_frame++;
#endif
      return true;
   }

   // DLAA / FSR / XeSS / Luma TAA in place of the game's TAA dispatch, on its inputs (t0 color, t1 depth, t3 motion vectors, u0 output) converted to what SR takes.
   // With SMAA T2x, only the motion vectors, then the TAA's input copied over its output (T2x antialiases before the bloom, see "DrawSMAAT2xOnScene").
   // Returns None, and the game's TAA runs, when both are off or an input, a shader or the scratch is missing.
   DrawOrDispatchOverrideType DrawSRInPlaceOfTAA(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data)
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      // The jitter comes from the camera built on this thread (the render thread), and SR needs the game's 8x jitter pattern to be active
      const CameraData camera = last_built_camera;
      const int32_t* jitter_mode = GetGameAddresses().jitter_mode;
      const bool t2x = IsSMAAT2xActive(device_data);
      const bool sr = device_data.sr_type != SR::Type::None && !device_data.sr_suppressed && jitter_mode && *jitter_mode == halton_jitter_mode;
      // A skipped frame resets SR's history at the next one, see "OnPresent"
      if ((!sr && !t2x) || native_device_context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !camera.valid)
         return DrawOrDispatchOverrideType::None;
      // Held through the dispatch so a shader reload cannot release it mid-use
      const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
      if (!HasShaders(device_data.native_compute_shaders, sr_inputs_shader_hash))
         return DrawOrDispatchOverrideType::None;
      // T2x replaces the TAA only if it can draw before the bloom
      if (t2x && !HasSMAAT2xShaders(device_data))
         return DrawOrDispatchOverrideType::None;

      com_ptr<ID3D11ShaderResourceView> srvs[4]; // t0 color, t1 depth, t3 motion vectors
      native_device_context->CSGetShaderResources(0, ARRAYSIZE(srvs), &srvs[0]);
      com_ptr<ID3D11UnorderedAccessView> output_uav;
      native_device_context->CSGetUnorderedAccessViews(0, 1, &output_uav);
      if (!srvs[0] || !srvs[1] || !srvs[3] || !output_uav)
         return DrawOrDispatchOverrideType::None;
      com_ptr<ID3D11Resource> source_color;
      srvs[0]->GetResource(&source_color);
      com_ptr<ID3D11Resource> source_depth;
      srvs[1]->GetResource(&source_depth);
      com_ptr<ID3D11Resource> output_color;
      output_uav->GetResource(&output_color);
      const uint2 output_size = GetViewTextureSize(output_uav.get()); // 0x0 unless a 2D texture

      auto* sr_instance_data = device_data.GetSRInstanceData();
      if (sr && (!sr_instance_data || output_size.x == 0 || output_size.y == 0 || output_size.x < sr_instance_data->min_resolution || output_size.y < sr_instance_data->min_resolution))
         return DrawOrDispatchOverrideType::None;
      // T2x: SMAA's metrics are the swapchain's, and the copy needs matching resources
      const uint2 swapchain_size = {uint32_t(device_data.output_resolution.x), uint32_t(device_data.output_resolution.y)};
      if (t2x && (output_size != swapchain_size || output_size.x == 0 || output_size.y == 0 || !AreResourcesEqual(source_color.get(), output_color.get())))
         return DrawOrDispatchOverrideType::None;

      // (Re)create the converted inputs at the TAA resolution. FSR has no 24 bit depth format, so it gets an R32_FLOAT copy; the other
      // upscalers read the game's D24S8 depth as is.
      const bool sr_inputs_changed = !game_device_data.sr_motion_vectors || !AreResourcesEqual(game_device_data.sr_motion_vectors.get(), output_color.get(), false);
      if (sr_inputs_changed)
      {
         CleanExtraSRResources(device_data);
      }
      const bool sr_depth_copy = device_data.sr_type == SR::Type::FSR;
      if (!sr_depth_copy)
      {
         game_device_data.sr_depth = nullptr;
         game_device_data.sr_depth_uav = nullptr;
      }
      const auto create_input = [&](DXGI_FORMAT format, com_ptr<ID3D11UnorderedAccessView>* uav, com_ptr<ID3D11Texture2D>* texture, com_ptr<ID3D11ShaderResourceView>* srv = nullptr)
      {
         const D3D11_TEXTURE2D_DESC desc = {.Width = output_size.x, .Height = output_size.y, .MipLevels = 1, .ArraySize = 1, .Format = format, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS};
         return CreateTextureWithViews(native_device, desc, uav, srv, texture);
      };
      bool created = true;
      if (!game_device_data.sr_motion_vectors)
      {
         // fp16 keeps the object MVs' precision (RT3 is R16G16_UNORM: 1/257 pixel steps) up to 8 pixels of motion, and is finer below
         created = create_input(DXGI_FORMAT_R16G16_FLOAT, std::addressof(game_device_data.sr_motion_vectors_uav), std::addressof(game_device_data.sr_motion_vectors), std::addressof(game_device_data.sr_motion_vectors_srv));
      }
      if (created && sr_depth_copy && !game_device_data.sr_depth)
      {
         created = create_input(DXGI_FORMAT_R32_FLOAT, std::addressof(game_device_data.sr_depth_uav), std::addressof(game_device_data.sr_depth));
      }
      // The masks, written every frame while used (an upscaler input that comes and goes restarts it): cleared, the mask target gives 0
      const bool write_masks = IsReactiveMaskUsed(device_data);
      auto& reactive_masks = game_device_data.reactive_masks;
      constexpr float zero[4] = {};
      if (created && write_masks && !reactive_masks.target.texture)
      {
         const D3D11_TEXTURE2D_DESC desc = {.Width = output_size.x, .Height = output_size.y, .MipLevels = 1, .ArraySize = 1, .Format = DXGI_FORMAT_R8G8_UNORM, .SampleDesc = {.Count = 1}, .Usage = D3D11_USAGE_DEFAULT, .BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET};
         created = CreateTextureWithViews(native_device, desc, nullptr, std::addressof(reactive_masks.target.srv), std::addressof(reactive_masks.target.texture), std::addressof(reactive_masks.target.rtv)) &&
                   create_input(DXGI_FORMAT_R8_UNORM, std::addressof(reactive_masks.reactive.uav), std::addressof(reactive_masks.reactive.texture)) &&
                   create_input(DXGI_FORMAT_R8_UNORM, std::addressof(reactive_masks.transparency.uav), std::addressof(reactive_masks.transparency.texture));
         if (created)
         {
            native_device_context->ClearRenderTargetView(reactive_masks.target.rtv.get(), zero);
         }
      }
      ASSERT_ONCE(created);
      if (!created)
      {
         CleanExtraSRResources(device_data);
         // Back to the game's TAA (and its jitter) until the upscaler is picked again
         if (sr)
         {
            device_data.sr_suppressed = true;
         }
         return DrawOrDispatchOverrideType::None;
      }
      game_device_data.sr_inputs_last_frame = cb_luma_global_settings.FrameIndex;
      game_device_data.sr_scene_color = output_color.get();
      const bool new_output = output_color != game_device_data.sr_outputs[0] && output_color != game_device_data.sr_outputs[1];

      // Convert the motion vectors and depth (null without the copy: its writes are dropped) and write the masks. The game's cb10, t1 and
      // t3 are still bound.
      const auto dispatch_inputs = [&]()
      {
         ID3D11UnorderedAccessView* const sr_inputs_uavs[] = {game_device_data.sr_motion_vectors_uav.get(), game_device_data.sr_depth_uav.get(),
            (write_masks ? reactive_masks.reactive.uav.get() : nullptr), (write_masks ? reactive_masks.transparency.uav.get() : nullptr)};
         ID3D11ShaderResourceView* const mask_srv = (write_masks ? reactive_masks.target.srv.get() : nullptr);
         native_device_context->CSSetUnorderedAccessViews(0, ARRAYSIZE(sr_inputs_uavs), sr_inputs_uavs, nullptr);
         native_device_context->CSSetShaderResources(5, 1, &mask_srv);
         SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::compute, LumaConstantBufferType::LumaData, (write_masks ? 1 : 0), uint32_t(g_sr_mv_mode), g_sr_reactive_scale, g_sr_reactive_threshold);
         native_device_context->CSSetShader(device_data.native_compute_shaders.at(sr_inputs_shader_hash).get(), nullptr, 0);
         native_device_context->Dispatch((output_size.x + 7) / 8, (output_size.y + 7) / 8, 1);
         ID3D11UnorderedAccessView* const null_uavs[ARRAYSIZE(sr_inputs_uavs)] = {};
         ID3D11ShaderResourceView* const null_srv = nullptr;
         native_device_context->CSSetUnorderedAccessViews(0, ARRAYSIZE(null_uavs), null_uavs, nullptr);
         native_device_context->CSSetShaderResources(5, 1, &null_srv);
         if (write_masks)
         {
            // Empty for the next frame's blended draws
            native_device_context->ClearRenderTargetView(reactive_masks.target.rtv.get(), zero);
         }
      };

      // T2x: the motion vectors alone (no SR, so no masks or depth copy), then the TAA's input as its output.
      if (t2x)
      {
         DrawStateStack<DrawStateStackType::Compute> compute_state_stack;
         compute_state_stack.Cache(native_device_context, device_data.uav_max_count);
         dispatch_inputs();
         compute_state_stack.Restore(native_device_context);
         native_device_context->CopyResource(output_color.get(), source_color.get());
         // The jitter phase from this frame's projection: its shift in y-down pixels (x: jitter_x * W / 2) is "SMAAT2xFrames::JitterShift"'s,
         // -0.25 for phase 0 and 0.25 for phase 1; none without jitter (the game's TAA gate). The game's 2x pattern can't be paused, so the
         // first frame after a gap jitters too, labelled by its own phase (SMAA-T2X-5).
         const auto phase_of_shift = [](float shift)
         { return (shift < 0.f ? 0 : (shift > 0.f ? 1 : -1)); };
         const int phase = phase_of_shift(camera.jitter_x * float(output_size.x) * 0.5f);
#if DEVELOPMENT
         // SMAA-T2X-2: the game's 2x pattern is assumed diagonal in y-down pixels; the y shift (NDC y up) must give the same phase
         const int phase_y = phase_of_shift(camera.jitter_y * float(output_size.y) * -0.5f);
         if (phase >= 0 && phase_y >= 0 && phase != phase_y)
         {
            g_smaa_t2x_phase_mismatches++;
         }
#endif
         game_device_data.t2x_phase = ((phase >= 0 && g_smaa_t2x_flip_phase) ? (phase ^ 1) : phase);
         game_device_data.t2x_mvs_frame = cb_luma_global_settings.FrameIndex;
         return DrawOrDispatchOverrideType::Replaced; // The game's TAA history isn't updated, as with SR
      }

      // Before "UpdateSettings": creating the feature can bind states
      DrawStateStack<DrawStateStackType::FullGraphics> draw_state_stack;
      DrawStateStack<DrawStateStackType::Compute> compute_state_stack;
      draw_state_stack.Cache(native_device_context, device_data.uav_max_count);
      compute_state_stack.Cache(native_device_context, device_data.uav_max_count);

      SR::SettingsData settings_data;
      settings_data.output_width = output_size.x;
      settings_data.output_height = output_size.y;
      settings_data.render_width = output_size.x;
      settings_data.render_height = output_size.y;
      settings_data.hdr = true; // TAA runs on the scene linear HDR color, before tonemapping
      settings_data.mvs_jittered = sr_mvs_jittered;
      // FSR's auto exposure clips highlights
      settings_data.auto_exposure = device_data.sr_type != SR::Type::FSR;
      settings_data.render_preset = dlss_render_preset;
      sr_implementations[device_data.sr_type]->UpdateSettings(sr_instance_data, native_device_context, settings_data);

      dispatch_inputs();

      SR::SuperResolutionImpl::DrawData draw_data;
      draw_data.source_color = source_color.get();
      draw_data.output_color = output_color.get();
      draw_data.motion_vectors = game_device_data.sr_motion_vectors.get();
      draw_data.depth_buffer = (sr_depth_copy ? game_device_data.sr_depth.get() : source_depth.get());
      draw_data.bias_mask = (write_masks ? reactive_masks.reactive.texture.get() : nullptr);
      draw_data.transparency_alpha = (write_masks ? reactive_masks.transparency.texture.get() : nullptr);
      draw_data.render_width = output_size.x;
      draw_data.render_height = output_size.y;
      // Projection jitter (NDC, y up) to the sample offset in pixels (y down)
      draw_data.jitter_x = camera.jitter_x * output_size.x * (sr_flip_jitter_x ? 0.5f : -0.5f);
      draw_data.jitter_y = camera.jitter_y * output_size.y * (sr_flip_jitter_y ? -0.5f : 0.5f);
      draw_data.vert_fov = (camera.projection_y_scale > 0.f ? (2.f * std::atan(1.f / camera.projection_y_scale)) : (60.f * float(M_PI) / 180.f)); // FSR fails without it
      if (camera.near_plane > 0.f && camera.far_plane > camera.near_plane)
      {
         draw_data.near_plane = camera.near_plane;
         draw_data.far_plane = camera.far_plane;
      }
      draw_data.reset = device_data.force_reset_sr || sr_inputs_changed;
      draw_data.output_recreated = new_output;
      device_data.force_reset_sr = false;

      const bool sr_succeeded = sr_implementations[device_data.sr_type]->Draw(sr_instance_data, native_device_context, draw_data);
      draw_state_stack.Restore(native_device_context);
      compute_state_stack.Restore(native_device_context);
      if (!sr_succeeded)
      {
         device_data.sr_suppressed = true; // As a failed input creation
         return DrawOrDispatchOverrideType::None;
      }
      if (new_output)
      {
         game_device_data.sr_outputs[1] = std::exchange(game_device_data.sr_outputs[0], output_color);
      }
      device_data.has_drawn_sr = true;
      return DrawOrDispatchOverrideType::Replaced; // The game's TAA history isn't updated, it's only read again if SR is turned off
   }

   void OnCreateDevice(ID3D11Device* native_device, DeviceData& device_data) override
   {
      device_data.game = new SaintsRowTheThirdRemasteredGameDeviceData;
   }

   DrawOrDispatchOverrideType OnDrawOrDispatch(ID3D11Device* native_device, ID3D11DeviceContext* native_device_context, CommandListData& cmd_list_data, DeviceData& device_data, reshade::api::shader_stage stages, const ShaderHashesList<OneShaderPerPipeline>& original_shader_hashes, bool is_custom_pass, bool& updated_cbuffers, std::function<void()>* original_draw_dispatch_func) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      if ((stages & reshade::api::shader_stage::compute) != reshade::api::shader_stage::compute)
      {
         const auto is_pixel_shader = [&](uint32_t hash)
         { return original_shader_hashes.Contains(hash, reshade::api::shader_stage::pixel); };
         if (is_pixel_shader(ambient_hash))
         {
            // The blended draws after the lighting write FSR's and Luma TAA's masks (see "DrawWithReactiveMask")
            if (!std::exchange(game_device_data.reactive_window_opened, true))
            {
               game_device_data.reactive_window = IsReactiveMaskUsed(device_data) && native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;
            }
            // Once per frame, and only when the game's SSAO is on
            if (g_gtao_enable && game_device_data.ssao_chain_ran_this_frame && !std::exchange(game_device_data.gtao_tried_this_frame, true))
            {
               game_device_data.gtao_succeeded = native_device_context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE && RunXeGTAO(native_device, native_device_context, cmd_list_data, device_data, &updated_cbuffers);
            }
            game_device_data.smaa_depth_srv = nullptr;
            if (g_smaa_enable)
            {
               native_device_context->PSGetShaderResources(0, 1, &game_device_data.smaa_depth_srv);
            }
         }
         else if (is_pixel_shader(video_hash))
         {
            com_ptr<ID3D11RenderTargetView> rtv;
            native_device_context->OMGetRenderTargets(1, &rtv, nullptr);
            D3D11_RENDER_TARGET_VIEW_DESC rtv_desc = {};
            if (rtv)
            {
               rtv->GetDesc(&rtv_desc);
            }
            // Core only binds the Luma settings itself when the game leaves both cbuffers to it. The flag tells the shader its target
            // (the swapchain) keeps AutoHDR highlights above 1.
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaSettings);
            SetLumaConstantBuffers(native_device_context, cmd_list_data, device_data, reshade::api::shader_stage::pixel, LumaConstantBufferType::LumaData, (rtv_desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? 1 : 0));
            updated_cbuffers = true;
#if DEVELOPMENT
            g_video_draws_this_frame++;
#endif
         }
         else if (g_smaa_enable && is_pixel_shader(fxaa_pixel_shader_hash) && DrawSMAAInPlaceOfFXAA(native_device, native_device_context, cmd_list_data, device_data, &updated_cbuffers))
         {
#if DEVELOPMENT
            g_smaa_draws_this_frame++;
#endif
            return DrawOrDispatchOverrideType::Replaced;
         }
         else if (game_device_data.reactive_window && original_draw_dispatch_func && *original_draw_dispatch_func && DrawWithReactiveMask(native_device, native_device_context, cmd_list_data, device_data, original_shader_hashes, *original_draw_dispatch_func))
         {
            return DrawOrDispatchOverrideType::Replaced;
         }
         return DrawOrDispatchOverrideType::None;
      }

      const auto is_compute_shader = [&](uint32_t hash)
      { return original_shader_hashes.Contains(hash, reshade::api::shader_stage::compute); };
      // XeGTAO writes the chain's only output at the ambient draw. While it works, the chain is skipped.
      if (is_compute_shader(ssao_prepare_1_hash))
      {
         game_device_data.ssao_chain_ran_this_frame = true;
      }
      if (g_gtao_enable && game_device_data.gtao_succeeded && std::any_of(std::begin(ssao_chain_hashes), std::end(ssao_chain_hashes), is_compute_shader))
      {
         // Only while XeGTAO can still run at the ambient: a shader reload would otherwise leave the previous frame's AO
         const std::shared_lock lock_shader_objects(s_mutex_shader_objects);
         if (HasXeGTAOShaders(device_data))
            return DrawOrDispatchOverrideType::Skip;
      }
      // The tonemap runs in every frame with a scene, whatever the anti-aliasing setting
      const bool tonemap = std::any_of(std::begin(tonemap_hashes), std::end(tonemap_hashes), is_compute_shader);
      // T2x antialiases the scene before the first of these reads it: the bloom prefilter (t1 scene, t0 luminance) or the tonemap (t0, t2)
      const uint32_t frame_index = cb_luma_global_settings.FrameIndex;
      if (game_device_data.t2x_mvs_frame == frame_index && game_device_data.t2x_resolved_frame != frame_index && (tonemap || is_compute_shader(bloom_prefilter_hash)))
      {
         DrawSMAAT2xOnScene(native_device, native_device_context, cmd_list_data, device_data, (tonemap ? 0 : 1), (tonemap ? 2 : 0));
      }
      if (tonemap)
      {
         device_data.has_drawn_main_post_processing = true;
         return DrawOrDispatchOverrideType::None;
      }
      if (std::none_of(std::begin(taa_hashes), std::end(taa_hashes), is_compute_shader))
         return DrawOrDispatchOverrideType::None;

      game_device_data.temporal_aa_this_frame = true; // "OnPresent" turns it into "device_data.taa_detected"
      // The next frame's AO history reads RT3 at the ambient, once its G-buffer pass has rewritten it
      game_device_data.gtao_object_motion_srv = nullptr;
      if (g_gtao_enable)
      {
         native_device_context->CSGetShaderResources(3, 1, &game_device_data.gtao_object_motion_srv);
      }

      game_device_data.reactive_window = false;
      return DrawSRInPlaceOfTAA(native_device, native_device_context, cmd_list_data, device_data);
   }

   void OnPresent(ID3D11Device* native_device, DeviceData& device_data) override
   {
      // Patched at the first present rather than at load time, once SteamStub has unpacked the game code
      if (!game_patches_applied)
      {
         game_patches_applied = true;
         // SR takes its jitter from the patched game code (see "GetGameAddresses")
         if (!GetGameAddresses().camera_build)
         {
            sr_game_tooltip = "Unsupported game executable version: Super Resolution can't engage.\n";
         }
         InstallHaltonJitterPattern();
         InstallCameraHooks();
#if DEVELOPMENT
         RegisterExeDevKnobs();
#endif
      }
      // SMAA T2x needs both offsets of the 2x pattern
      SetJitterIndexFix(g_fix_native_taa_jitter || IsSMAAT2xActive(device_data));

      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.smaa_depth_srv = nullptr;
      // Scratch of a feature turned off or idle goes back, on the render thread between frames, Core's SMAA intermediates included
      if (game_device_data.smaa_scratch.width != 0 && cb_luma_global_settings.FrameIndex - game_device_data.smaa_scratch.last_frame > idle_release_frames)
      {
         game_device_data.smaa_scratch = {};
         ReleaseSMAAIntermediates(device_data);
      }
      if (game_device_data.gtao_scratch.width != 0 && (!g_gtao_enable || cb_luma_global_settings.FrameIndex - game_device_data.gtao_scratch.last_frame > idle_release_frames))
      {
         game_device_data.gtao_scratch = {};
         game_device_data.gtao_ssao_uav = nullptr;
         game_device_data.gtao_object_motion_srv = nullptr;
      }
#if DEVELOPMENT
      g_ssao_chain_last_frame = game_device_data.ssao_chain_ran_this_frame;
      g_gtao_ran_last_frame = game_device_data.gtao_tried_this_frame && game_device_data.gtao_succeeded;
      g_gtao_history_ran_last_frame = std::exchange(g_gtao_history_ran_this_frame, 0);
      g_gtao_history_restart_last_frame = std::exchange(g_gtao_history_restart_this_frame, 0);
      g_gtao_history_object_motion_last_frame = std::exchange(g_gtao_history_object_motion_this_frame, 0);
      g_gtvbao_fast_noise_last_frame = std::exchange(g_gtvbao_fast_noise_this_frame, 0);
      g_taa_ran_last_frame = game_device_data.temporal_aa_this_frame;
      g_smaa_draws_last_frame = std::exchange(g_smaa_draws_this_frame, 0);
      g_smaa_t2x_resolves_last_frame = std::exchange(g_smaa_t2x_resolves_this_frame, 0);
      g_video_draws_last_frame = std::exchange(g_video_draws_this_frame, 0);
#endif
#if DEVELOPMENT
      // "MV Debug View" through Core's debug draw: the SR motion vectors (absolute, already in pixels) or the reactive mask
      {
         ID3D11Texture2D* debug_texture = nullptr;
         DXGI_FORMAT debug_format = DXGI_FORMAT_UNKNOWN;
         switch (g_mv_debug_view)
         {
         case 1:
            debug_texture = game_device_data.sr_motion_vectors.get();
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::Abs;
            debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::RedOnly | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
            break;
         case 2:
            debug_texture = game_device_data.reactive_masks.reactive.texture.get();
            debug_format = DXGI_FORMAT_R8_UNORM;
            debug_draw_options |= (uint32_t)DebugDrawTextureOptionsMask::RedOnly;
            debug_draw_options &= ~((uint32_t)DebugDrawTextureOptionsMask::Abs | (uint32_t)DebugDrawTextureOptionsMask::UVToPixelSpace);
            break;
         }
         if (debug_texture)
         {
            D3D11_TEXTURE2D_DESC desc;
            debug_texture->GetDesc(&desc);
            debug_draw_auto_clear_texture = false;
            device_data.debug_draw_texture = debug_texture;
            device_data.debug_draw_texture_format = (debug_format != DXGI_FORMAT_UNKNOWN ? debug_format : desc.Format);
            device_data.debug_draw_texture_size = {desc.Width, desc.Height, 1, 1};
         }
         else if (device_data.debug_draw_texture && (device_data.debug_draw_texture.get() == game_device_data.sr_motion_vectors.get() || device_data.debug_draw_texture.get() == game_device_data.reactive_masks.reactive.texture.get()))
         {
            device_data.debug_draw_texture = nullptr;
         }
      }
#endif
      game_device_data.ssao_chain_ran_this_frame = false;
      game_device_data.gtao_tried_this_frame = false;
      device_data.taa_detected = std::exchange(game_device_data.temporal_aa_this_frame, false);
      // SR resolves more detail than the game's TAA, so sharpen texture sampling while it draws (-1 at native resolution, 0 for XeSS).
      // The offset is added to the game's own sampler bias, which is unknown, so the game's TAA keeps it unchanged.
      if (enable_samplers_upgrade)
      {
         SetTextureMipLodBias(nullptr, device_data, (device_data.has_drawn_sr ? SR::GetMipLODBias(device_data.sr_type, device_data.render_resolution.y, device_data.output_resolution.y) : 0.f));
      }
      // Any frame SR didn't draw (off, skipped, failed, no TAA dispatch) restarts its history at the next one
      const bool sr_active = LatchSRFrame(device_data);
      if (game_device_data.sr_motion_vectors && cb_luma_global_settings.FrameIndex - game_device_data.sr_inputs_last_frame > idle_release_frames)
      {
         CleanExtraSRResources(device_data);
      }
      // SMAA T2x's targets go with it, or when idle (in-game Anti-Aliasing not TAA, menus)
      if (!IsSMAAT2xActive(device_data) || cb_luma_global_settings.FrameIndex - game_device_data.t2x_mvs_frame > idle_release_frames)
      {
         game_device_data.t2x_frames.Release();
         game_device_data.t2x_input = {};
         game_device_data.t2x_output = {};
         game_device_data.t2x_scene_uav = nullptr;
      }
      // The masks go with the mode that used them (the other inputs stay for DLSS and XeSS)
      if (game_device_data.reactive_masks.target.texture && !IsReactiveMaskUsed(device_data))
      {
         game_device_data.reactive_masks = {};
      }
      game_device_data.reactive_window = false;
      game_device_data.reactive_window_opened = false;
#if DEVELOPMENT
      g_reactive_draws_last_frame = std::exchange(g_reactive_draws_this_frame, 0);
      g_reactive_depth_tested_skips_last_frame = std::exchange(g_reactive_depth_tested_skips_this_frame, 0);
      g_reactive_unpatched_last_frame = std::exchange(g_reactive_unpatched_this_frame, 0);
#endif
      // Only switched on changes, so the development combo stays usable
      if (int32_t* jitter_mode = GetGameAddresses().jitter_mode; jitter_mode && sr_active != halton_jitter_mode_applied)
      {
         halton_jitter_mode_applied = sr_active;
         *jitter_mode = (sr_active ? halton_jitter_mode : vanilla_jitter_mode);
      }
   }

   void CleanExtraSRResources(DeviceData& device_data) override
   {
      auto& game_device_data = GetGameDeviceData(device_data);
      game_device_data.reactive_masks = {};
      game_device_data.sr_scene_color = nullptr;
      game_device_data.sr_motion_vectors = nullptr;
      game_device_data.sr_motion_vectors_uav = nullptr;
      game_device_data.sr_motion_vectors_srv = nullptr;
      game_device_data.sr_depth = nullptr;
      game_device_data.sr_depth_uav = nullptr;
      for (auto& output : game_device_data.sr_outputs)
      {
         output = nullptr;
      }
   }

   void LoadConfigs() override
   {
      reshade::get_config_value(nullptr, NAME, "SMAAEnable", g_smaa_enable);
      reshade::get_config_value(nullptr, NAME, "SMAAT2x", g_smaa_t2x);
      reshade::get_config_value(nullptr, NAME, "XeGTAOEnable", g_gtao_enable);
      reshade::get_config_value(nullptr, NAME, "GTVBAOEnable", g_gtvbao_enable);
      reshade::get_config_value(nullptr, NAME, "FixNativeTAAJitter", g_fix_native_taa_jitter);
      auto& settings = cb_luma_global_settings.GameSettings;
      reshade::get_config_value(nullptr, NAME, "RCASSharpness", settings.RCASSharpness);
      reshade::get_config_value(nullptr, NAME, "Exposure", settings.Exposure);
      reshade::get_config_value(nullptr, NAME, "Contrast", settings.Contrast);
      reshade::get_config_value(nullptr, NAME, "Saturation", settings.Saturation);
      reshade::get_config_value(nullptr, NAME, "HighlightsDesaturation", settings.HighlightsDesaturation);
      reshade::get_config_value(nullptr, NAME, "ColorGradingIntensity", settings.ColorGradingIntensity);
      reshade::get_config_value(nullptr, NAME, "BloomIntensity", settings.BloomIntensity);
      reshade::get_config_value(nullptr, NAME, "VignetteIntensity", settings.VignetteIntensity);
      reshade::get_config_value(nullptr, NAME, "FilmGrainIntensity", settings.FilmGrainIntensity);
      reshade::get_config_value(nullptr, NAME, "Dithering", settings.Dithering);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDREnable", settings.VideoAutoHDREnable);
      reshade::get_config_value(nullptr, NAME, "VideoAutoHDRBoost", settings.VideoAutoHDRBoost);
   }

   void DrawImGuiSettings(DeviceData& device_data) override
   {
      auto& settings = cb_luma_global_settings.GameSettings;
      const auto& defaults = default_luma_global_game_settings;

      ImGui::SeparatorText("Anti-Aliasing");
      DrawSettingCheckbox("SMAA Enable", "SMAAEnable", &g_smaa_enable, true, "Replaces the game's FXAA with SMAA (only active when in-game Anti-Aliasing is set to FXAA; with TAA, see SMAA T2x).");
      // Shown off while an upscaler is selected (SMAA-T2X-4)
      const bool sr_selected = device_data.sr_type != SR::Type::None;
      ImGui::BeginDisabled(!g_smaa_enable);
      DrawSettingCheckbox("SMAA T2x", "SMAAT2x", &g_smaa_t2x, false, "Replaces the game's TAA with SMAA T2x (smoother edges and less shimmering, by blending each frame with the previous one; requires Anti-Aliasing set to TAA in the game's display settings).\nCan look slightly softer in motion. Needs SMAA Enable. Not used with DLSS/FSR/XeSS or Luma TAA.", sr_selected);
      ImGui::EndDisabled();
      // A frame with a scene but no TAA pass: the in-game Anti-Aliasing is FXAA or off
      if (device_data.has_drawn_main_post_processing_previous && !device_data.taa_detected && (sr_selected || (g_smaa_enable && g_smaa_t2x)))
      {
         ImGui::TextColored(ImVec4(1.f, 0.6f, 0.f, 1.f), "DLAA, FSR, XeSS, Luma TAA and SMAA T2x need Anti-Aliasing set to TAA in the game's display settings.");
      }
      // Canon deviation (docs/UI-Toggle-Standard.md): RCAS runs after any anti-aliasing, in place of the game's disabled sharpen
      DrawSettingSlider("RCAS Sharpness", "RCASSharpness", &settings.RCASSharpness, defaults.RCASSharpness, 0.f, 1.f, "Sharpening applied on top of anti-aliasing (0 = off). Replaces the game's Sharpen setting.");

      ImGui::SeparatorText("Grade");
      DrawSettingSlider("Exposure", "Exposure", &settings.Exposure, defaults.Exposure, 0.f, 2.f, "Overall image brightness (1 = vanilla).");
      DrawSettingSlider("Contrast", "Contrast", &settings.Contrast, defaults.Contrast, 0.f, 2.f, "Overall image contrast, HDR only (1 = vanilla).");
      DrawSettingSlider("Saturation", "Saturation", &settings.Saturation, defaults.Saturation, 0.f, 2.f, "Color saturation, HDR only (1 = vanilla).");
      DrawSettingSlider("Highlights Desaturation", "HighlightsDesaturation", &settings.HighlightsDesaturation, defaults.HighlightsDesaturation, 0.f, 1.f, "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).");
      DrawSettingSlider("Color Grading Intensity", "ColorGradingIntensity", &settings.ColorGradingIntensity, defaults.ColorGradingIntensity, 0.f, 1.f, "Strength of the game's own color grading (1 = vanilla, 0 = neutral).");

      ImGui::SeparatorText("Bloom");
      DrawSettingSlider("Bloom Intensity", "BloomIntensity", &settings.BloomIntensity, defaults.BloomIntensity, 0.f, 2.f, "Bloom strength (1 = vanilla, 0 = none).");

      ImGui::SeparatorText("Ambient Occlusion");
      DrawSettingCheckbox("XeGTAO Enable", "XeGTAOEnable", &g_gtao_enable, true, "Replaces the game's SSAO with XeGTAO (cleaner, more accurate ambient occlusion; requires Ambient Occlusion enabled in the game's display settings).");
      DrawSettingCheckbox("GT-VBAO Enable", "GTVBAOEnable", &g_gtvbao_enable, false, "Replaces XeGTAO's occlusion with GT-VBAO (less dark halo around thin objects). Needs XeGTAO Enable.", !g_gtao_enable, false);
#if DEVELOPMENT || TEST
      ImGui::BeginDisabled(!g_gtao_enable);
      ImGui::SliderFloat("GTAO Final Value Power", &g_gtao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Midtone darkness of the occlusion (1.2 = default: ~1x the vanilla SSAO in plain scenes, ~1.45x where normal maps add detail; 2.2 = Intel default). Not saved.");
      }
      ImGui::SliderFloat("GT-VBAO Final Value Power", &g_gtvbao_final_value_power, 0.3f, 4.5f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("GT-VBAO's darkness dial, in place of the one above while GT-VBAO Enable is on. Not saved.");
      }
      ImGui::SliderFloat("GTAO Radius Override", &g_gtao_radius_override, 0.f, 5.f, "%.3f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Radius in metres at 8 m view depth, scaled with depth (0 = the shader's EFFECT_RADIUS). Not saved.");
      }
      ImGui::SliderFloat("GTAO History Weight", &g_gtao_history_weight, 0.f, 0.98f, "%.2f");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("How much of the previous frames' occlusion is kept while a temporal AA runs (TAA, DLAA, FSR, XeSS, Luma TAA).\n0 = off (two denoise passes instead). Not saved.");
      }
#if DEVELOPMENT // the shader's debug blocks exist in DEVELOPMENT only
      ImGui::Combo("GTAO Debug View", &g_gtao_debug_view, "Off\0Depth gradient\0Normals\0AO x8\0Edges\0");
      if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
      {
         ImGui::SetTooltip("Written to the game's SSAO texture, so it shows through the ambient light. Not saved.");
      }
#endif
      ImGui::EndDisabled();
#endif

      ImGui::SeparatorText("Effects");
      DrawSettingSlider("Vignette Intensity", "VignetteIntensity", &settings.VignetteIntensity, defaults.VignetteIntensity, 0.f, 1.f, "Scales the game's vignette darkening (1 = vanilla, 0 = none).");
      DrawSettingSlider("Film Grain Intensity", "FilmGrainIntensity", &settings.FilmGrainIntensity, defaults.FilmGrainIntensity, 0.f, 1.f, "Scales the game's film grain (1 = vanilla, 0 = off).");
      DrawSettingCheckbox("Video AutoHDR", "VideoAutoHDREnable", &settings.VideoAutoHDREnable, defaults.VideoAutoHDREnable, "Adds HDR highlights to pre-rendered videos (HDR only).");
      ImGui::BeginDisabled(settings.VideoAutoHDREnable <= 0.5f);
      DrawSettingSlider("Video HDR Boost", "VideoAutoHDRBoost", &settings.VideoAutoHDRBoost, defaults.VideoAutoHDRBoost, 0.f, 1.f, "Video highlight strength (0 = off).");
      ImGui::EndDisabled();
      DrawSettingCheckbox("Dithering", "Dithering", &settings.Dithering, defaults.Dithering, "Reduces gradient banding.");

      ImGui::SeparatorText("UI");
      // Session only, so a restart never comes back without a HUD
      bool hide_gameplay_ui = settings.HideGameplayUI > 0.5f;
      if (ImGui::Checkbox("Hide Gameplay UI", &hide_gameplay_ui))
      {
         settings.HideGameplayUI = (hide_gameplay_ui ? 1.f : 0.f);
      }
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Disables the in-game UI.");
      }

      ImGui::SeparatorText("Fixes");
      // SR uses its own jitter, the fix is shown as always on
      const bool sr_active = device_data.sr_type != SR::Type::None && !device_data.sr_suppressed;
      DrawSettingCheckbox("Fix Native TAA Jitter", "FixNativeTAAJitter", &g_fix_native_taa_jitter, true, "The game's TAA only uses half of the detail it was designed to gather over frames. This fixes it, for a sharper, steadier image.\nDLAA, FSR, XeSS and Luma TAA always use their own fix, SMAA T2x always uses this one.", sr_active || IsSMAAT2xActive(device_data), true);
   }

#if DEVELOPMENT
   void DrawImGuiDevSettings(DeviceData& device_data) override
   {
      ImGui::SeparatorText("TAA Jitter");
      if (int32_t* jitter_mode = GetGameAddresses().jitter_mode)
      {
         ImGui::Combo("TAA Jitter Pattern", jitter_mode, "None\0"
                                                         "2x\0"
                                                         "4x\0"
                                                         "8x Halton (SR)\0");
         if (ImGui::IsItemHovered())
         {
            ImGui::SetTooltip("Game TAA jitter: D3D MSAA sample patterns, with 8x replaced by Halton. SR requires 8x. Reset when SR changes. Not saved.");
         }
      }
      else
      {
         ImGui::TextDisabled("Unsupported SRTTR.exe build: jitter controls unavailable");
      }
      ImGui::SeparatorText("Super Resolution");
      ImGui::Checkbox("Flip Jitter X", &sr_flip_jitter_x);
      ImGui::SameLine();
      ImGui::Checkbox("Flip Jitter Y", &sr_flip_jitter_y);
      if (ImGui::Checkbox("MVs Jittered", &sr_mvs_jittered))
      {
         device_data.force_reset_sr = true;
      }
      ImGui::Combo("MV Mode", &g_sr_mv_mode, "Game\0"
                                             "Camera Only\0"
                                             "Objects Only\0"
                                             "Zero\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("The motion vectors SR (and SMAA T2x) get. Game: the object MVs where the game wrote them, the camera reprojection (cb10 matReprojection) elsewhere.\n"
                           "Camera Only: the camera reprojection everywhere. Objects Only: none on the static world. Zero: none. Not saved.");
      }
      ImGui::Combo("MV Debug View", &g_mv_debug_view, "Off\0"
                                                      "Motion Vectors\0"
                                                      "Reactive Mask\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Shows the SR motion vectors (absolute, in pixels) or the reactive mask through Core's debug draw. Not saved.");
      }
      ImGui::Checkbox("Reactive Mask", &g_sr_reactive_enable);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("FSR's and Luma TAA's reactive and transparency & composition masks from the particles (blended draws without\na depth test between the lighting and the TAA). Not saved.");
      }
      ImGui::SliderFloat("Reactive Scale", &g_sr_reactive_scale, 0.f, 4.f, "%.2f");
      ImGui::SliderFloat("Reactive Threshold", &g_sr_reactive_threshold, 0.f, 1.f, "%.2f");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Scaled reactivity under it is 0, over it 0.9 (AMD's binary mask; AMD 0.2, default 0.5: lower makes static glows shake). 0: the scaled reactivity itself. Not saved.");
      }
      ImGui::TextDisabled("Reactive draws %u, depth tested skips %u, unpatched %u", g_reactive_draws_last_frame, g_reactive_depth_tested_skips_last_frame, g_reactive_unpatched_last_frame);
      ImGui::TextDisabled("Camera: jitter %.6f %.6f NDC, fov %.2f deg, near %.3f, far %.1f", last_built_camera.jitter_x, last_built_camera.jitter_y, (last_built_camera.projection_y_scale > 0.f ? (2.f * std::atan(1.f / last_built_camera.projection_y_scale) * 180.f / float(M_PI)) : 0.f), last_built_camera.near_plane, last_built_camera.far_plane);

      ImGui::SeparatorText("SMAA");
      ImGui::Checkbox("SMAA Predication", &g_smaa_predication);
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Finds edges by geometry (plane deviation of the scene depth) as well as by colour, so texture detail stays sharp while silhouettes are antialiased. Not saved.");
      }
      ImGui::Combo("SMAA Predication Debug View", &g_smaa_debug_view, "Off\0Edges\0Predication\0");
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Replaces the frame with SMAA's edges (red = horizontal, green = vertical) or the predication edge-ness (red).\nToggle SMAA Predication to compare: texture detail should lose edges, silhouettes keep them.");
      }

      ImGui::SeparatorText("Diagnostics");
      if (ImGui::Button("Log Camera Builds"))
      {
         camera_log_calls_left = 200;
      }
      if (ImGui::IsItemHovered())
      {
         ImGui::SetTooltip("Writes the next 200 camera projection builds (counter, TAA gates, jitter row) and counter increments to ReShade.log.\nThe passes' cbuffers and textures: the Luma MCP (luma_read_cbuffer, luma_read_resource, luma_trace_*).");
      }
   }
#endif

   void PrintImGuiAbout() override
   {
      ImGui::PushTextWrapPos(0.f);
      ImGui::Text(
         "Luma for \"Saints Row: The Third Remastered\" is developed by DristoforColumb and is open source and free.\n"
         "It adds HDR, replaces the game's TAA with DLAA, FSR 3/4 or XeSS native anti-aliasing, Luma TAA or SMAA T2x, its FXAA with SMAA and its SSAO with XeGTAO or GT-VBAO, plus 16x anisotropic filtering and a fix for the game's TAA jitter.\n"
         "Set Anti-Aliasing in the game's display settings to TAA for DLAA, FSR, XeSS, Luma TAA and SMAA T2x, or to FXAA for SMAA, and enable Ambient Occlusion for XeGTAO.\n"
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
      Globals::SetGlobals(PROJECT_NAME, "Saints Row: The Third Remastered Luma mod", "", 1);

      // Scene, UI and video are composed into the swapchain by the last draw of the frame
      swapchain_format_upgrade_type = TextureFormatUpgradesType::AllowedEnabled;
      swapchain_upgrade_type = SwapchainUpgradeType::scRGB;
      // The SDR swapchain is R8G8B8A8_UNORM_SRGB, but the compose writes it through an UNORM RTV, so it holds gamma values as in Saints Row IV
      force_vanilla_swapchain_gamma = true;
      // The scene, TAA and tonemap outputs are r11g11b10_float at swapchain resolution: fp16 removes banding in HDR highlights.
      // The GUI layer (with Bink video) and the TAA history stay RGBA8; the GUI layer's UNORM clamp is what bounds the Bink YCbCr conversion.
      texture_format_upgrades_type = TextureFormatUpgradesType::AllowedEnabled;
      texture_upgrade_formats = {reshade::api::format::r11g11b10_float};
      texture_format_upgrades_2d_size_filters = (uint32_t)TextureFormatUpgrades2DSizeFilters::SwapchainResolution;

      // Anisotropic samplers get 16x AF and the SR mip bias offset (added to the game's bias)
      enable_samplers_upgrade = true;
      samplers_upgrade_mode = 4;

      for (const uint32_t hash : compose_hashes)
      {
         redirected_shader_hashes["Compose"].insert(std::format("{:08X}", hash));
      }
      for (const uint32_t hash : compose_gui_hashes)
      {
         redirected_shader_hashes["ComposeGUI"].insert(std::format("{:08X}", hash));
      }

      game = new SaintsRowTheThirdRemastered();
   }
   // The camera hook detour lives in this module: remove it before it unloads. On an unload (not the process exit) the game's jitter goes back
   // to vanilla too, as a later load starts from the 2x pattern (the Halton code stays, it's only reached in mode 3).
   else if (ul_reason_for_call == DLL_PROCESS_DETACH)
   {
      reshade::unregister_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<unused_target_slot, reactive_slot>);
      if (lpReserved == nullptr && game_patches_applied)
      {
         if (int32_t* jitter_mode = GetGameAddresses().jitter_mode)
         {
            *jitter_mode = vanilla_jitter_mode;
         }
         SetJitterIndexFix(false);
      }
      MinHook::Detach(&camera_build_hook);
#if DEVELOPMENT
      MinHook::Detach(&camera_counter_increment_hook);
#endif
   }

   // FALSE when the add-on didn't register with ReShade: then no events either. Once per DLL load ("OnInit" can run twice).
   if (CoreMain(hModule, ul_reason_for_call, lpReserved) && ul_reason_for_call == DLL_PROCESS_ATTACH)
   {
      // FSR's and Luma TAA's masks: every game blend state max blends "reactive_slot" (see "DrawWithReactiveMask")
      reshade::register_event<reshade::addon_event::create_pipeline>(PatchedDraws::OnCreateBlendState<unused_target_slot, reactive_slot>);
   }

   return TRUE;
}
