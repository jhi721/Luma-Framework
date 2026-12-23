#include "Luma.hpp"
#include "DeviceData/ViewProjectionCamera.hpp"
#include "Display/DXGI/DXGISwapchain.hpp"
#include "Draw/Draw.hpp"
#include "Effects/FrameGeneration/FrameGeneration.hpp"
#include "Effects/MotionVectors/D3D11/D3D11MotionVectors.hpp"
#include "Effects/RCAS/D3D11/D3D11Rcas.hpp"
#include "Effects/SMAA/D3D11/D3D11Smaa.hpp"
#include "Effects/SuperResolution/D3D11/D3D11SuperResolution.hpp"
#include "Resources/D3D11/D3D11ResourceDatabase.hpp"
#include "Shaders/D3D11/D3D11Variants.hpp"
#include "Shaders/ShaderDatabase.hpp"
#include "System/MemoryScan.hpp"
#include "UI/UI.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstring>
#include <d3d11_1.h>
#include <deque>
#include <format>
#include <functional>
#include <mutex>
#include <nvapi.h>
#include <optional>
#include <safetyhook.hpp>
#include <shared_mutex>
#include <span>
#include <unordered_set>
#include <utility>
#include <vector>
#include <wrl/client.h>

using namespace Luma;
using Microsoft::WRL::ComPtr;

// Mass Effect: Andromeda is an x64 D3D11 game (Frostbite 3).
namespace {
using Math::uint2;

// TAA color-resolve CS, the DLSS/FSR injection point. The game ships it as 4 logic variants x 2 tile sizes (32x16 for
// warp-32/NVIDIA, 8x8 for wave-64/AMD and Intel) and picks the tile by GPU at runtime, so each vendor dispatches another hash
// of the same pass (each pair is instruction-identical, e.g. 0x70E49B83 (8x8) == 0xD7E13B2A (32x16)): the whole set is hooked,
// one perm alone silently no-ops SR on the other vendors. Wider variants with extra t5/t6 SRVs and u4/u5 UAVs aren't hooked
// until confirmed to be this resolve, not a temporal SSR/AO pass.
constexpr uint32_t TAA_RESOLVE[] = {
   0xD7E13B2A,
   0x70E49B83, // variant A  (32x16 / 8x8)
   0xFE348A4C,
   0x174F06D1, // variant B
   0x789DECF6,
   0x3D06A19E, // variant C
   0x960B6C89,
   0x1986BDD0, // variant D
   // E family: the same quality ladder without the t2 mask input and u0 mask output (96% identical body, tile twins
   // identical), used by the main menu and loading background. Its I/O is a subset of A-D (t0/t1/t3/t4 in, u2/u3 out).
   0x1C0D65CC,
   0x3DD7FD62, // variant E-A (32x16 / 8x8)
   0x40918D68,
   0xCEF1D745, // variant E-B
   0xCFB58943,
   0xA1AA9997, // variant E-C
   0x2F3D250F,
   0x633550DF, // variant E-D
};
// DOF variant of the resolve (dialogue, cutscenes): it also filters the DOF CoC temporally (t5/t6 r16f current and history in,
// u4/u5 out; the DOF setup CS reads u4 right after). Cancelling it would leave u4/u5 stale and break the bokeh, so it runs
// natively first and SR then overwrites only its u2/u3 color.
constexpr uint32_t TAA_RESOLVE_DOF[] = {
   0x42871661,
   0xA280FBF8, // variant DOF-A (32x16 / 8x8)
   0x6514D8F7,
   0x34C459FC, // variant DOF-B
   0x631EF4A0,
   0xEBA90095, // variant DOF-C
   0x65882783,
   0x3BEAC6F3, // variant DOF-D
   // E + DOF: the E family with the CoC filter (no t2 mask / u0), never seen drawn; found by its bindings.
   // Same handling: its t0/t1/t3/u2/u3 are the ones SR reads and writes.
   0x86CD4399,
   0xAD22261B, // (32x16 / 8x8)
   0xF17DBBA3,
   0x44EF3967,
   0x814F8264,
   0x275B1D73,
   0x233592F5,
   0xDF0033AB,
};

constexpr uint32_t FXAA = 0x5B81D1F2; // FXAA PS — replaced with SMAA
constexpr uint32_t GBUFFER_VS_A = 0xC089424D; // gbuffer VS that binds the main camera CB at VS slot 2
constexpr uint32_t GBUFFER_VS_B = 0xFF93953D; // (reliable jitter capture point)
// PS that turns the D24 reverse-Z depth into the game's linear view depth (r32_float, metres; near / device Z), the SMAA
// predication source. Drawn twice per frame, in gameplay and the main menu alike; the second write is the final depth.
constexpr uint32_t LINEAR_DEPTH = 0xDE1C9EB9;
// Every present's (a fullscreen triangle), whatever its pixel shader. The scene is at t0 and the UI in a layer of its own at t1.
constexpr uint32_t PRESENT_VS = 0x7C7C9CCB;
constexpr UINT PRESENT_UI_SLOT = 1;
// Native AO ("HBAO Full" = interleaved GTAO, all before the resolve, at the render size): the deinterleave splits depth (times
// cb0[5].x) and normals into 4x4 layers of a quarter size, the horizon pass traces them and writes the full-size AO target
// (r8g8b8a8: .x AO, .yzw bent normal, read by the tiled lighting), then a depth-aware blur X into a temporary and Y back.
constexpr uint32_t AO_DEINTERLEAVE = 0xAFD03D17;
constexpr uint32_t AO_HORIZON = 0x3DC1C671;
constexpr uint32_t AO_BLUR_X = 0xA93EB2C5;
constexpr uint32_t AO_BLUR_Y = 0xC4844743;
// HBAO (the menu's non-Full HBAO): the same blurs at half size after a depth-only deinterleave and its own horizon (same
// interface), then a depth-aware 2x upsample into the engine's AO target
constexpr uint32_t AO_HALF_DEINTERLEAVE = 0xBC7C85BE;
constexpr uint32_t AO_HALF_HORIZON = 0x758910F2;
constexpr uint32_t AO_UPSAMPLE = 0x4B94634E;
// SSAO: pixel shaders at half size (the AO, a horizontal and a vertical blur), then the same kind of upsample (R8)
constexpr uint32_t SSAO = 0xF93F1662;
constexpr uint32_t SSAO_BLUR_X = 0xB654AC8B;
constexpr uint32_t SSAO_BLUR_Y = 0x0722BC95;
constexpr uint32_t SSAO_UPSAMPLE = 0x795E2F51;
enum class AOMode : uint8_t
{
   HBAOFull,
   HBAO, // The menu's non-Full HBAO
   SSAO
};

constexpr uint8_t AOModeBit(AOMode mode)
{
   return uint8_t(1u << uint8_t(mode));
}

// The passes "RunOutputSizedAOPass" runs at the output size: the modes each belongs to (the CS blurs serve both HBAO modes),
// the mode it starts (it decides for the frame) and the modes it ends (then scaled down into the engine's AO target)
struct OutputSizedAOPass
{
   uint32_t hash = 0;
   uint8_t modes = 0;
   uint8_t first_of = 0;
   uint8_t last_of = 0;
   UINT cb_rows = 0; // Its dcl_constantbuffer size
   bool pixel = false;
   uint32_t runs_as = 0; // A quality permutation with the interface and constants of this pass (else its own hash)
};

constexpr uint8_t HBAO_FULL_BIT = AOModeBit(AOMode::HBAOFull);
constexpr uint8_t HBAO_BIT = AOModeBit(AOMode::HBAO);
constexpr uint8_t SSAO_BIT = AOModeBit(AOMode::SSAO);
constexpr OutputSizedAOPass OUTPUT_SIZED_AO_PASSES[] = {
   {.hash = AO_DEINTERLEAVE, .modes = HBAO_FULL_BIT, .first_of = HBAO_FULL_BIT, .cb_rows = 24},
   {.hash = AO_HORIZON, .modes = HBAO_FULL_BIT, .cb_rows = 8},
   {.hash = AO_BLUR_X, .modes = HBAO_FULL_BIT | HBAO_BIT, .cb_rows = 2},
   {.hash = AO_BLUR_Y, .modes = HBAO_FULL_BIT | HBAO_BIT, .last_of = HBAO_FULL_BIT, .cb_rows = 2},
   {.hash = AO_HALF_DEINTERLEAVE, .modes = HBAO_BIT, .first_of = HBAO_BIT, .cb_rows = 6},
   {.hash = AO_HALF_HORIZON, .modes = HBAO_BIT, .cb_rows = 8},
   {.hash = AO_UPSAMPLE, .modes = HBAO_BIT, .last_of = HBAO_BIT, .cb_rows = 1},
   {.hash = SSAO, .modes = SSAO_BIT, .first_of = SSAO_BIT, .cb_rows = 6, .pixel = true},
   {.hash = SSAO_BLUR_X, .modes = SSAO_BIT, .cb_rows = 4, .pixel = true},
   {.hash = SSAO_BLUR_Y, .modes = SSAO_BIT, .cb_rows = 4, .pixel = true},
   {.hash = SSAO_UPSAMPLE, .modes = SSAO_BIT, .last_of = SSAO_BIT, .cb_rows = 1},
   // Quality permutations (shader dump census): horizons with other step and direction counts, blurs with another kernel
   // (window 101 instead of 103), upsamples. The deinterleave lookalike 0x735582C6 (c0/c5.y read) stays native: a first pass
   // the table doesn't know leaves the whole frame's AO at the render size.
   {.hash = 0x8F27ABBC, .modes = HBAO_FULL_BIT | HBAO_BIT, .cb_rows = 8, .runs_as = AO_HORIZON},
   {.hash = 0xE6B00EB6, .modes = HBAO_FULL_BIT | HBAO_BIT, .cb_rows = 8, .runs_as = AO_HORIZON},
   {.hash = 0xCD9F40EA, .modes = HBAO_FULL_BIT | HBAO_BIT, .cb_rows = 8, .runs_as = AO_HORIZON},
   {.hash = 0x3CDF3475, .modes = HBAO_FULL_BIT | HBAO_BIT, .cb_rows = 8, .runs_as = AO_HORIZON},
   {.hash = 0x26724A38, .modes = HBAO_FULL_BIT | HBAO_BIT, .cb_rows = 2, .runs_as = AO_BLUR_X},
   {.hash = 0xC161C7BF, .modes = HBAO_FULL_BIT | HBAO_BIT, .cb_rows = 2, .runs_as = AO_BLUR_X},
   {.hash = 0x91E7D397, .modes = HBAO_FULL_BIT | HBAO_BIT, .last_of = HBAO_FULL_BIT, .cb_rows = 2, .runs_as = AO_BLUR_Y},
   {.hash = 0xCB371E7D, .modes = HBAO_FULL_BIT | HBAO_BIT, .last_of = HBAO_FULL_BIT, .cb_rows = 2, .runs_as = AO_BLUR_Y},
   {.hash = 0x4E82236F, .modes = HBAO_BIT | SSAO_BIT, .last_of = HBAO_BIT | SSAO_BIT, .cb_rows = 1, .runs_as = AO_UPSAMPLE},
   {.hash = 0x7DF12F5D, .modes = HBAO_BIT | SSAO_BIT, .last_of = HBAO_BIT | SSAO_BIT, .cb_rows = 1, .runs_as = AO_UPSAMPLE},
};
// Tonemap PS (a 33^3 LUT after a PQ shaping or a 32^3 one after an SDR shaping, also writes the luma for FXAA): its RT0 is
// display-encoded and bounded, the FXAA pass' input, and only UI and the final encode follow it. RCAS runs on it under DLSS/FSR;
// upscaling, it draws at the output size. Every permutation in the shader dump (census: the LUT shaping and the luma): {PQ | 4
// SDR shapings} x {luma at RT1 | in RT0's alpha} x post quality x {distortion warp | chromatic aberration} x {radial lens warp} x
// {film grain | screen overlay}; the bloom is t2 or t3.
constexpr uint32_t TONEMAP[] = {0xB6A91712, 0x376C116B, 0xE3D57A10, 0xEB91AB31, 0x339025EE, 0x71562FF9, 0x18AC2B1A, 0x66BE1F36, 0x18F31608, 0xF8A12BF4, 0x62D3752D, 0xA42A680A,
   0x0C6BB88C, 0x0FEEC7CA, 0x13AD94B8, 0x23293C1D, 0x312C9FC2, 0x48148C49, 0x6071CFCE, 0x71677DB7, 0x75D88114, 0x77867D5B, 0x7DF2AAD4, 0x85A01ECD,
   0x87E726AA, 0x95DED713, 0xA4484C9D, 0xAFAA1401, 0xB7063CB6, 0xD4DAE5C3, 0xE60E2385, 0xF96E5DEC, 0x07CB39D2, 0x0C1A7388, 0x16C8E34C, 0x38A6FC4F,
   0x39DAD2F8, 0x3F438316, 0x513EBF50, 0x53AE0ABA, 0x550BDE9C, 0x60876A69, 0x678EC571, 0x6E3E7622, 0x701B6924, 0x8C333515, 0x8D596A79, 0x91DD4F7C,
   0x93F57093, 0x96A4573A, 0x97AF86B4, 0x992597D0, 0xA26DC150, 0xA304AFDF, 0xA4123D0B, 0xA822C123, 0xAEBDCDE5, 0xB1530A4B, 0xC4CA5450, 0xCBD6D4ED,
   0xD7108AE9, 0xE22BF9E4, 0xF1B20524, 0xF2CDD044,
   // The same 64 with an SDR shaping into a 32^3 LUT (filmic + sRGB, gamma 2.2, two log curves) instead of the PQ one
   0x006F5E61, 0x0072F8D2, 0x007F73D3, 0x014028A1, 0x0409DC30, 0x0448B213, 0x04960F36, 0x05DF24FA, 0x0693A91F, 0x0AE79C24, 0x0B939EF3, 0x0BAB9305,
   0x0D7028AA, 0x0E9CB7D7, 0x0FF4B088, 0x1255DA1F, 0x1259F9C1, 0x1373156D, 0x1395D6D1, 0x163DC793, 0x163FB625, 0x164B85CB, 0x16A04764, 0x187B575F,
   0x18FAAC0B, 0x1A18A319, 0x1AF6CAD6, 0x1B7ABE73, 0x1B7F5F65, 0x1B9502CF, 0x1CC82BE5, 0x1D04C3F5, 0x1D22B4EC, 0x1D4AA5C0, 0x1D87AD42, 0x1F2CFB3A,
   0x20165658, 0x2112B3E5, 0x218F4E00, 0x22E3FF9F, 0x23D93C93, 0x246CBCF0, 0x25F130CC, 0x27E283A0, 0x2AC1030E, 0x2C0EF2BD, 0x2C783D46, 0x2DDD0509,
   0x2F68CBB3, 0x2FAD5D31, 0x2FBDD104, 0x31DCCDC2, 0x3221BB38, 0x3226F201, 0x3284B166, 0x328BBB59, 0x32B001FB, 0x331BF91B, 0x33FE4872, 0x341A41EB,
   0x35A0C016, 0x363356AF, 0x3756D9A2, 0x384B721B, 0x39AFF254, 0x3A9F303E, 0x3AD0F8E7, 0x3BCC0F88, 0x3CD6CB86, 0x3E164067, 0x3E1F14E6, 0x3E2F754B,
   0x3E77ABE2, 0x40073197, 0x4111126F, 0x42AE611A, 0x43E36203, 0x442A9940, 0x4565FFD4, 0x45DFAC51, 0x461BDB68, 0x464E0FEE, 0x4689F332, 0x46A1FC8E,
   0x47055661, 0x49D9C7EB, 0x49FD82E9, 0x4A2B141C, 0x4A3B3A69, 0x4B0FE250, 0x4DDCA16D, 0x4EB1F1EE, 0x4FE81586, 0x501E1E73, 0x5320F05D, 0x533CB37E,
   0x53F6C6AD, 0x540B4A6F, 0x54304EE6, 0x5447EEEC, 0x562A2D15, 0x56F10E1A, 0x57918A44, 0x58DE7D97, 0x58F851B7, 0x593480E2, 0x59CA307B, 0x5CA9D777,
   0x5E2E55DE, 0x5F3762CF, 0x62A7DEAA, 0x63CE07A8, 0x6500E605, 0x658741C4, 0x66616248, 0x69F90409, 0x6BC5274C, 0x6BD139DF, 0x6CCF3706, 0x6D027FAD,
   0x6E18FA92, 0x6E401C44, 0x6F9CD761, 0x6FD4584F, 0x70103F5B, 0x714A20B2, 0x725E5ACE, 0x754E8427, 0x75556D1D, 0x774B9E93, 0x787B368E, 0x7A75D35A,
   0x7A84A689, 0x7E291A9A, 0x86428251, 0x894220F0, 0x89993B33, 0x89AAB1DC, 0x8A1C958B, 0x8B500F0A, 0x8B674872, 0x8B8CFA8D, 0x8BFC8417, 0x8C5D3712,
   0x8D173FA8, 0x8D24A337, 0x8E610E3C, 0x8F540120, 0x8F6BD040, 0x8F777225, 0x907173D1, 0x93C2681F, 0x970E289A, 0x977943EC, 0x97846417, 0x983FF1AF,
   0x98A6D78D, 0x99C44C64, 0x9B851419, 0x9CB6B59B, 0x9D587860, 0x9EFB0918, 0x9F994B58, 0xA04A5313, 0xA0754060, 0xA09F94D0, 0xA11E6DB1, 0xA22B149A,
   0xA76F5420, 0xA7B31C2A, 0xA8143FB3, 0xA8C66DC2, 0xA9E54F1B, 0xAAEB94C1, 0xABA5FE8A, 0xAC92E0FF, 0xADD03661, 0xAF8860FB, 0xB0BC18E6, 0xB0C1E8BB,
   0xB18789C7, 0xB1F188E6, 0xB511F77D, 0xB576F538, 0xB82254E5, 0xB9C13DB0, 0xB9EB4190, 0xBA10D64E, 0xBB8080A4, 0xBC520955, 0xBC9D58A1, 0xBD5A5513,
   0xBF36C8DD, 0xC02B7D37, 0xC0583078, 0xC1A0AAA0, 0xC260204C, 0xC2AD3993, 0xC2C2DCFD, 0xC5B31BC0, 0xC600F967, 0xC678D3B7, 0xC7F37E1E, 0xC836ED3F,
   0xC84396A4, 0xC85C3B19, 0xC955FB2C, 0xCC4BA163, 0xCD3B5BF7, 0xCFCC047A, 0xD02F5FA7, 0xD0C112CD, 0xD187D2D0, 0xD19AEB12, 0xD241423B, 0xD49BAAAE,
   0xD54F22CA, 0xD63AC035, 0xD83047A3, 0xD84FB858, 0xD97D0DC0, 0xDB056906, 0xDB4826F1, 0xDB952F3E, 0xDC61AD05, 0xDD6A8CDD, 0xDDF2A9DA, 0xDFCC1B96,
   0xE0C7A8D4, 0xE2C767FB, 0xE3CBFE7C, 0xE3CEE786, 0xE534333E, 0xE5641232, 0xE740CBA8, 0xE9295138, 0xE9DA3A76, 0xEB91D898, 0xEC13C15C, 0xEC644E95,
   0xECA15A18, 0xED829F26, 0xEE2DDF04, 0xEE5797B9, 0xEEB91C1B, 0xEFBB961B, 0xF156264A, 0xF222DD6D, 0xF286116E, 0xF6E6D93A, 0xF6F5D783, 0xF730E758,
   0xF988DD5A, 0xFBAB6080, 0xFBB7739A, 0xFE1211CB};
// Motion blur, upscaling: the whole chain runs at the output size (see "DrawOutputSizedMotionBlurPass"). Tile max passes (a
// column and a row pass per stage, one or two stages by resolution; the first stage reads the motion vectors), the tile
// neighbourhood, the velocity buffer, then the gather: {20 px tiles} x {step per tap} x {Karis weights}, the 20 px rows replaced
// to read the tile size from cb0[0].y like the others (see "Includes/MotionBlur.hlsl").
constexpr uint32_t MB_TILE_COLUMNS_FROM_MV = 0xEF28CAAC;
constexpr uint32_t MB_TILE_ROWS_FROM_MV = 0x4C0E6DE6;
constexpr uint32_t MB_TILE_COLUMNS = 0x47305294;
constexpr uint32_t MB_TILE_ROWS = 0xFDCCD82A;
constexpr uint32_t MB_TILE_NEIGHBOURHOOD = 0x63700321;
constexpr uint32_t MB_VELOCITY = 0x2DDB2655;
constexpr uint32_t MOTION_BLUR[] = {MB_TILE_COLUMNS_FROM_MV, MB_TILE_ROWS_FROM_MV, MB_TILE_COLUMNS, MB_TILE_ROWS, MB_TILE_NEIGHBOURHOOD, MB_VELOCITY, 0xB5AEF3E2, 0x812EA2D8, 0x5DADB8F2,
   0x04678ABA, 0xF502F7C9, 0x05953C5C, 0x298A15CE, 0x9D5D747F};

// Depth of field (Frostbite sprite bokeh), upscaling: the whole chain after the resolve runs at the output size (see
// "DrawOutputSizedDoFPass"). A small-CoC blur along x then y, the sprite build into append buffers, the sprite binning, the bokeh
// sprites into layers, the layer upsamples, the composite. Every permutation in the shader dump (opcode census).
// The blur: one row per axis and window border (the next power of two of its radius, cb0[3].x, which the engine keeps at every
// resolution: the native 4K one is the 1080p one)
struct DoFBlurPass
{
   uint32_t hash;
   bool columns;
};

constexpr DoFBlurPass DOF_BLUR_PASSES[] = {
   {0x25A74FB4, false},
   {0xC5A152D9, false},
   {0xFB0AE8E9, false},
   {0xDB44B3C5, false},
   {0x282B5286, false},
   {0xF3FDCB87, false},
   {0xAE03BF02, false},
   {0xEDEFF8A4, false},
   {0xA76DB70F, true},
   {0x49A9B7F9, true},
   {0x9CBA3C1D, true},
   {0x15E9C5A5, true},
   {0x0E052B80, true},
   {0xCCB52708, true},
   {0x6661DBE1, true},
   {0x52C75ECC, true},
};

// The sprite build: 6 or 3 buckets, with or without the far layers' overflow bucket (u7), at full or half resolution ("half": a
// thread per 2x2 pixels, with a depth input t1 for the 2x2 reduction), with or without the 2x2 sprite merge (group shared memory)
struct DoFSpriteBuildPass
{
   uint32_t hash;
   bool half;
};

constexpr DoFSpriteBuildPass DOF_SPRITE_BUILD_PASSES[] = {
   {0x1B4FC37F, false},
   {0x381D24CA, false},
   {0x8E607FE0, false},
   {0x8EB3F435, true},
   {0x5F5C22F7, true},
   {0xD9BD89E1, true},
   {0x8ECC3E07, false},
   {0x52FDC5EA, false},
   {0xAB8003D0, false},
   {0x048A6A90, true},
   {0xEBA9BB3B, true},
   {0x0E6B40E3, true},
};
constexpr uint32_t DOF_SPRITE_BIN = 0x82B58778;
constexpr uint32_t DOF_SPRITE = 0xEBF62A30;
constexpr uint32_t LAYER_RESAMPLE = 0x30F1A5E7; // Also the bloom's 1x1: a layer resample only between the sprites and the composite
// The composite, by the layers it reads (near t12, far array t10, the extra layers t4/t5/t7/t8)
constexpr uint32_t DOF_COMPOSITE[] = {0x4E197292, 0xBF21B4E5, 0x212369F4, 0xCE52ACCB, 0x69A9A8E5, 0x45A42EF5, 0x967D9C96, 0x44AF10E2};
// Bloom, upscaling: the whole chain at the output size (see "BuildOutputSizedBloom"). The engine blurs the post chain's last target
// into that target's own mips, each level a column pass from the previous mip into a temporary then a row pass into the mip: the
// first level by its own pair, the next ones by a variant per axis, a fixed tap halving or any ratio (weights from cb0[1].xy). Then
// the last mip into a 1x1 ("LAYER_RESAMPLE") and an upsample per mip up to mip 1, the tonemap's t3.
constexpr uint32_t BLOOM_PYRAMID[] = {
   0x643373FF, // The first level's columns
   0x836ADD97, // The first level's rows
   0xC8442A34, // Columns, halving
   0xE87BB0B1, // Rows, halving
   0xC705D213, // Columns, any ratio
   0xC00AAFAD, // Rows, any ratio
};
constexpr uint32_t BLOOM_UPSAMPLE = 0x8744747A; // mip * cb0[3] + previous * cb0[4], cb0[3] = 1 / the upsample count
// The scanner overlay, upscaling: at the output size (see "GetOutputSizedDepthStencil"). Into a render-sized RGBA8 overlay (the
// tonemap's t3, point sampled): the scanned objects' meshes (depth test against the scene's depth, the outline marking stencil bit
// 128, the fill testing it; the aimed object's fill is another permutation), then their glow: a fill where the scene's stencil
// bit 1 is set, a blur (see "POST_BLUR_PASSES"), added back where the stencil is clear ("LAYER_RESAMPLE").
// Outline, fill, the aimed object's fill, glow mask, then the fills of the other highlight colors
constexpr uint32_t SCANNER[] = {0xB73F1E71, 0x19BB0BE5, 0xC3C08F2B, 0x2EF4225E, 0x7E05C06D, 0x91B007B8, 0xF764A98B};

// Frostbite's separable blurs (shader dump census), one axis each: c0.xy the texel size, the taps at a multiple of it or at uv
// offsets in the .x / .z of the next rows ("offsets", a bit per row and component from c1.x: x, z, x, z...), the weights in .y /
// .w. The engine keeps their px at every resolution (the scanner's glow: -1.458 / 0.486 px at 0.5 and 1.0), so at the output
// size the texel size and the offsets follow the output's texels.
struct PostBlurPass
{
   uint32_t hash;
   bool columns;
   uint16_t offsets;
};

constexpr PostBlurPass POST_BLUR_PASSES[] = {
   {0x34F810BB, true, 0b1},
   {0xE0D762DA, false, 0b1},
   {0xC5688D54, true, 0b11},
   {0xDB18CC73, false, 0b11},
   {0xA6A01019, true, 0b111},
   {0x60592A06, false, 0b111},
   {0xB12E894F, true, 0b1111},
   {SSAO_BLUR_Y, false, 0b1111}, // Also the SSAO blur, before the upscaler
   {0xC363180A, true, 0b1111111},
   {0x413B1833, false, 0b1111111},
   {0xDFF23CB3, true, 0b111111111111111},
   {0x54497978, false, 0b111111111111111},
   {0x01742927, true, 0},
   {0x33BEEB32, false, 0},
   {0x533E5D8A, true, 0},
   {0x3C389EA3, false, 0},
   {0x809824ED, true, 0},
   {0x031BB878, false, 0},
   {SSAO_BLUR_X, true, 0}, // Also the SSAO blur, before the upscaler
   {0x0595EAF9, false, 0},
   {0x35692B77, true, 0},
   {0x8ACBB228, false, 0},
   {0xC04D7A74, true, 0},
   {0x806DCA42, false, 0},
};
// The pixel inputs of the post passes Luma maps to their twins (the depth of field composite reads t0..t12)
constexpr UINT POST_MAX_INPUTS = 13;
// DLSS far_plane stand-in: MEA's reverse-Z projection has no finite far plane, and DLSS only uses it to linearize depth.
constexpr float CAM_FAR = 100000.f;

constexpr UINT POST_MAX_ROWS = 9; // The redirected passes' b0 rows (the widest blur's, see "POST_BLUR_PASSES")
} // namespace

struct Luma::Game::GameDeviceData
{
   uint32_t frame = 1;
   uint2 back_buffer_size = {}; // What the game asked for: the upscalers' output
   uint2 render_size = {}; // The scene's at the last upscaler draw, the back buffer's without one
   uint2 output_size = {}; // The upscaler's output at its last draw
   ComPtr<ID3D11SamplerState> point_clamp;
   ComPtr<ID3D11SamplerState> linear_clamp;
   int32_t applied_hdr = -1; // The NvapiHdr::requested_hdr the swapchain has

   // --- Camera state captured once per frame from the per-view camera CB (CPU map pointer + bound offset) ---
   bool cam_valid_this_frame = false;

   // The CPU map pointers of the large dynamic CB rings this frame (see "OnMap"), read by bound offset with no GPU readback. Mapped on
   // both the immediate and Frostbite worker threads, hence the mutex. Reset each present.
   struct MapRecord
   {
      uint64_t handle = 0;
      const void* data = nullptr; // nullptr = banned (seen DISCARD-mapped)
      uint64_t size = 0;
   };

   struct MapCache
   {
      std::shared_mutex mutex;
      static constexpr int32_t MAX_MAPS = 16;
      MapRecord recs[MAX_MAPS] = {};
      int32_t count = 0;
      bool logged_full = false; // One-shot MAX_MAPS warning

      // Caller holds "mutex"
      int32_t Find(uint64_t handle) const
      {
         for (int32_t i = 0; i < count; ++i)
         {
            if (recs[i].handle == handle)
               return i;
         }
         return -1;
      }
   };

   MapCache map_cache;
   // The immediate context's ID3D11DeviceContext1 (bound-range CB queries), queried once. Non-owning: the device owns its
   // immediate context for its whole lifetime.
   ID3D11DeviceContext1* immediate_context1 = nullptr;

   // Where the camera CB was last found by the resolve's probe, to avoid probing all 28 combos every frame
   struct CameraSlot
   {
      bool compute = false;
      UINT slot = 0;
   };

   std::optional<CameraSlot> cam_probe_slot;
   float cam_jitter_clip_x = 0.f; // raw [6].z
   float cam_jitter_clip_y = 0.f; // raw [7].z
   float cam_near = 0.06f; // [8].w
   float cam_proj_m11 = 0.f; // [7].y (vertical FOV for FSR)
   // The scene size at the last hooked resolve, or at the linear depth pass for frame generation without one: keys the camera
   // capture at draws other than the gbuffer pass (0 = none yet)
   uint2 scene_size = {};

   // --- SR (the upscaler writes "sr_output", copied into u2/u3) ---
   ComPtr<ID3D11Texture2D> sr_output;
   ComPtr<ID3D11ShaderResourceView> sr_output_srv; // t0 of the format-converting hand-off CS
   ComPtr<ID3D11Texture2D> sr_exposure; // 1x1 (see "CaptureExposure")
   ComPtr<ID3D11ShaderResourceView> sr_exposure_srv;
   ComPtr<ID3D11Texture2D> sr_depth; // FSR 3 (it has no D24S8 input) and frame generation
   ComPtr<ID3D11ShaderResourceView> sr_depth_srv;
   ComPtr<ID3D11RenderTargetView> sr_depth_rtv;
   uint2 sr_depth_size = {};

   // --- Frame generation. Core reads its inputs at present, when the engine has reused its own textures: the depth ("sr_depth") and
   // motion vectors are copies. ---
   bool fg_active = false; // Decided at present for the whole next frame
   uint32_t fg_inputs_frame = UINT32_MAX; // The last frame with its depth, motion vectors and camera published
   uint32_t fg_resolve_frame = UINT32_MAX; // The last frame with a TAA resolve (its inputs are published there)
   uint32_t fg_hudless_frame = UINT32_MAX;
   uint32_t fg_depth_frame = UINT32_MAX; // The last frame "sr_depth" was filled at the linear depth pass (no TAA resolve)
   ComPtr<ID3D11Texture2D> fg_mvs;
   ComPtr<ID3D11ShaderResourceView> fg_mvs_srv;
   ComPtr<ID3D11RenderTargetView> fg_mvs_rtv;
   uint2 fg_mvs_size = {};
   ComPtr<ID3D11Texture2D> fg_hudless;
   ComPtr<ID3D11ShaderResourceView> fg_hudless_srv;
   ComPtr<ID3D11RenderTargetView> fg_hudless_rtv;
   DXGI_FORMAT fg_hudless_format = DXGI_FORMAT_UNKNOWN;
   uint2 fg_hudless_size = {};
   const ID3D11Resource* game_back_buffer = nullptr; // Only compared: a reference would make the game's resize fail

   // The per-view CB's view-projection (column vectors, relative to the camera's position, jittered) and the position in meters
   struct CameraView
   {
      uint32_t frame = UINT32_MAX;
      float view_projection[16] = {};
      float position[3] = {};
   };

   CameraView cam_view; // Only while "fg_active"
   CameraView fg_previous_view; // Of the last published inputs, unjittered

   void ReleaseFrameGeneration()
   {
      fg_mvs_rtv.Reset();
      fg_mvs_srv.Reset();
      fg_mvs.Reset();
      fg_hudless_rtv.Reset();
      fg_hudless_srv.Reset();
      fg_hudless.Reset();
      fg_previous_view = {};
   }

   void ReleaseDepthCopy()
   {
      sr_depth_rtv.Reset();
      sr_depth_srv.Reset();
      sr_depth.Reset();
   }

   // Decided at present for the whole next frame: an upscaler runs and hasn't failed
   bool sr_active = false;
   bool sr_drawn = false;
   bool reset_sr = true;
   Effects::SR::Type failed_provider = Effects::SR::Type::None; // SR stays off until another one is picked
   Effects::SR::Type last_provider = Effects::SR::Type::None;
   uint32_t sr_failed_frames = 0; // In a row
   uint32_t taa_resolve_frame = UINT32_MAX; // The last frame with a TAA resolve SR can replace (the render scale needs one)
   bool taa_detected = false; // Latched
   bool scene = false; // The last frame's tonemap ran

   // --- Upscaling (the upscaler drew above the render size): the frame from the tonemap on at the output size. The engine's
   // tonemap target stays render sized; Luma's "upscaled_scene" replaces it for every later draw that reads or writes it (the
   // letterbox bars, the present). All but the textures are this frame's, reset at present. ---
   // NVIDIA: every pass after the upscaler runs at the output size. An engine resource of this frame maps to its output-sized
   // "twin": u2 to the upscaler's output, the depth and motion vectors to point stretched copies, a redirected pass's target to
   // Luma's. Later passes read the twins; the tonemap draws from its scene's twin. None = not upscaling this frame.
   struct OutputTwin
   {
      ComPtr<ID3D11Resource> engine;
      ComPtr<ID3D11ShaderResourceView> srv;
      ComPtr<ID3D11Resource> luma; // The twin's resource when Luma owns it (a target or buffer to write)
      ComPtr<ID3D11UnorderedAccessView> uav; // A buffer twin's append view, a texture twin's typed view
      bool engine_current = false; // The engine resource has this frame's content too (a stretched or rescaled copy)
   };

   std::vector<OutputTwin> output_twins;

   // The redirected passes' targets and the depth of field's append buffers, reused by description across frames (deques: their
   // addresses stay valid). "in_use" is this frame's.
   struct PooledTarget
   {
      ComPtr<ID3D11Texture2D> texture;
      ComPtr<ID3D11ShaderResourceView> srv;
      ComPtr<ID3D11RenderTargetView> rtv;
      ComPtr<ID3D11UnorderedAccessView> uav;
      bool in_use = false;
   };

   std::deque<PooledTarget> output_targets;

   struct PooledBuffer
   {
      ComPtr<ID3D11Buffer> buffer;
      ComPtr<ID3D11ShaderResourceView> srv;
      ComPtr<ID3D11UnorderedAccessView> uav;
      UINT elements = 0;
      bool in_use = false;
   };

   std::deque<PooledBuffer> output_buffers;
   ComPtr<ID3D11Buffer> post_cb; // The redirected passes' patched b0
   ComPtr<ID3D11Buffer> tonemap_cb; // The tonemap's b0 with the effect sliders (see "WrapTonemapEffects")
   // The motion blur's first tile stage stride this frame (engine, output)
   uint32_t mb_stride = 0;
   uint32_t mb_output_stride = 0;
   // The depth of field's layer upsamples run between its sprites and its composite this frame (the same PS also downsamples the
   // bloom from the composite's mips, which have a twin too)
   bool dof_layers_open = false;
   // A post pass failed at the output size: the rest of the frame's post runs natively (see "FallBackToRenderSize")
   bool post_fallback = false;
   // The bloom at the output size: the engine's pyramid shaders (by "BLOOM_PYRAMID", kept from their first dispatch), Luma's
   // pyramid (every mip, a view of each) and this frame's engine target it stands in for (none = the bloom runs natively)
   ComPtr<ID3D11ComputeShader> bloom_shaders[std::size(BLOOM_PYRAMID)];
   ComPtr<ID3D11Texture2D> bloom_pyramid;
   ComPtr<ID3D11ShaderResourceView> bloom_pyramid_srv;
   std::vector<ComPtr<ID3D11ShaderResourceView>> bloom_mip_srvs;
   std::vector<ComPtr<ID3D11UnorderedAccessView>> bloom_mip_uavs;
   ComPtr<ID3D11Resource> bloom_scene;
   // The scene's depth-stencil at the output size (see "GetOutputSizedDepthStencil"), the engine's it holds this frame (none = not
   // filled yet), and the resample's depth-stencil states (depth, then a stencil bit each)
   ComPtr<ID3D11Texture2D> output_depth_stencil;
   ComPtr<ID3D11DepthStencilView> output_depth_stencil_dsv;
   ComPtr<ID3D11Resource> output_depth_stencil_engine;
   ComPtr<ID3D11DepthStencilState> resample_depth_stencil_states[9];
   bool scanner_open = false; // The scanner's overlay drew at the output size this frame
   ComPtr<ID3D11Resource> tonemap_target; // The engine's tonemap target, once the tonemap drew
   // The tonemap drew into "upscaled_scene" from its scene's twin. Else (a render-sized pass ran between: DOF) it drew the
   // engine's target at the render size, stretched into "upscaled_scene" at the first read.
   bool tonemap_upscaled = false;
   bool upscaled_scene_filled = false;
   ComPtr<ID3D11Texture2D> upscaled_scene;
   ComPtr<ID3D11ShaderResourceView> upscaled_scene_srv;
   ComPtr<ID3D11RenderTargetView> upscaled_scene_rtv;

   void ReleaseUpscaledScene()
   {
      upscaled_scene_rtv.Reset();
      upscaled_scene_srv.Reset();
      upscaled_scene.Reset();
      output_targets.clear();
      output_buffers.clear();
      post_cb.Reset();
      ReleaseBloomPyramid();
      output_depth_stencil_dsv.Reset();
      output_depth_stencil.Reset();
   }

   void ReleaseBloomPyramid()
   {
      bloom_mip_uavs.clear();
      bloom_mip_srvs.clear();
      bloom_pyramid_srv.Reset();
      bloom_pyramid.Reset();
   }

   OutputTwin* FindOutputTwinRecord(ID3D11Resource* engine)
   {
      // The latest: a resource the engine reuses within the frame gets a new twin
      const auto twin = std::find_if(output_twins.rbegin(), output_twins.rend(), [engine](const OutputTwin& candidate) { return candidate.engine.Get() == engine; });
      return twin != output_twins.rend() ? &*twin : nullptr;
   }

   ID3D11ShaderResourceView* FindOutputTwin(ID3D11Resource* engine)
   {
      const OutputTwin* const twin = FindOutputTwinRecord(engine);
      return twin ? twin->srv.Get() : nullptr;
   }

   // --- Native AO at the output size while upscaling (see "RunOutputSizedAOPass"), all at "size" ---
   struct OutputSizedAO
   {
      uint32_t frame = UINT32_MAX; // The frame its first pass ran at the output size: the later ones follow
      uint32_t broken_frame = UINT32_MAX; // A later pass failed that frame: the rest are skipped
      uint2 size = {};
      uint2 render_size = {}; // The engine's AO target size that frame
      AOMode mode = AOMode::HBAOFull; // HBAO/SSAO: the passes before the upsample run at "size" / 2
      // Inputs stretched (point) to the output size: linear depth (r32: the Full deinterleave's and blurs' t0, the upsample's
      // t1), normals and material ids (Full only)
      ComPtr<ID3D11Texture2D> depth, normals, material;
      ComPtr<ID3D11ShaderResourceView> depth_srv, normals_srv, material_srv;
      ComPtr<ID3D11RenderTargetView> depth_rtv, normals_rtv, material_rtv;
      // HBAO/SSAO only, at "size" / 2: the linear depth (the deinterleave's, SSAO's, blurs' and upsample's) and the AO before
      // the upsample
      ComPtr<ID3D11Texture2D> half_depth, half_result;
      ComPtr<ID3D11ShaderResourceView> half_depth_srv, half_result_srv;
      ComPtr<ID3D11RenderTargetView> half_depth_rtv, half_result_rtv;
      ComPtr<ID3D11UnorderedAccessView> half_result_uav;
      // The 16 deinterleaved layers (depth, normals; HBAO only), the AO target at the output size and the blur's temporary (at
      // the passes' size)
      ComPtr<ID3D11Texture2D> layer_depth, layer_normals, result, blur;
      ComPtr<ID3D11ShaderResourceView> layer_depth_srv, layer_normals_srv, result_srv, blur_srv;
      ComPtr<ID3D11RenderTargetView> blur_rtv;
      ComPtr<ID3D11UnorderedAccessView> layer_depth_uav, layer_normals_uav, result_uav, blur_uav;
      ComPtr<ID3D11Buffer> cb; // A pass's constants, copied from the engine's and patched
      ComPtr<ID3D11Resource> engine_target; // The engine's AO target, and the view Luma scales the result down into
      ComPtr<ID3D11RenderTargetView> engine_target_rtv;
   };

   OutputSizedAO ao;

   // The game's linear view depth (the RT of "LINEAR_DEPTH", keyed by its resource): SMAA predication's source and the
   // half AO's depth. A capture from an earlier frame (the pass didn't draw) is not used.
   ComPtr<ID3D11Resource> scene_depth;
   ComPtr<ID3D11ShaderResourceView> srv_scene_depth;
   uint32_t scene_depth_frame = UINT32_MAX;

   // --- SMAA (replaces the game's FXAA pass in FXAA AA mode) ---
   // Predication: "scene_depth" turned into an edge-ness mask by the depth-extract CS
   ComPtr<ID3D11Texture2D> predication;
   ComPtr<ID3D11UnorderedAccessView> predication_uav;
   ComPtr<ID3D11ShaderResourceView> predication_srv;
   uint2 predication_size = {};

   void ReleasePredication()
   {
      predication_uav.Reset();
      predication_srv.Reset();
      predication.Reset();
   }

   // RCAS's input: SMAA's output, or the tonemap's under SR (both display-encoded)
   ComPtr<ID3D11Texture2D> tex_rcas_input;
   ComPtr<ID3D11RenderTargetView> tex_rcas_input_rtv;
   ComPtr<ID3D11ShaderResourceView> tex_rcas_input_srv;
   uint2 rcas_input_size = {};

   void ReleaseRCAS()
   {
      tex_rcas_input_rtv.Reset();
      tex_rcas_input_srv.Reset();
      tex_rcas_input.Reset();
   }

   // The frames SMAA and RCAS last ran, for "IDLE_RELEASE_FRAMES"
   uint32_t smaa_frame = 0;
   uint32_t sharpen_frame = 0;
};

namespace {
using Game::DrawResult;
using Game::GameDeviceData;
using Game::D3D11::Call;
using Resources::LumaCBuffers::cb_luma_global_settings;
namespace DB = Resources::Database;
namespace SR = Effects::SR;
namespace FG = Effects::FG;
using DrawFunction = std::function<void()>;

constexpr uint32_t HDR = 1; // LumaSettings.DisplayMode
// Presents after which SMAA's and RCAS's resources go once they stopped running
constexpr uint32_t IDLE_RELEASE_FRAMES = 600;
constexpr int32_t MAX_SR_JITTER_PHASES = 64;
// Failed SR draws in a row after which it stays off (about as long as its shaders take to compile)
constexpr uint32_t MAX_SR_FAILED_FRAMES = 600;
// Frames without frame generation's inputs after which the overlay says what it needs
constexpr uint32_t MAX_FG_MISSING_FRAMES = 60;
constexpr float MIN_RENDER_SCALE = 0.5f;

// The settings the shaders don't read (bools are 0 or 1)
int32_t SMAAEnable = 1;
float RCASSharpness = 0.f;
int32_t SMAAPredication = 1; // Predicate SMAA on geometry, using the game's linear view depth
float SMAAPredTolerance = 0.02f; // Plane deviation counted as a full edge, as a fraction of view depth
int32_t DisableTAASharpening = 0;
int32_t ImproveTAAJitter = 1;
int32_t SRJitterPhases = 0; // 0 = the upscaler's own count
float RenderScale = 1.f; // Applies only while an upscaler draws
float Exposure = 1.f;
float BloomIntensity = 1.f;
float VignetteIntensity = 1.f;
float FilmGrainIntensity = 1.f;
float ChromaticAberrationIntensity = 1.f;

// Default signs are the stable trail-free set: MV flip X+Y, jitter flip Y; jitter flip X shakes.
#if DEVELOPMENT
int32_t MVFlipX = 1; // -> MV X scale = -0.5*W
int32_t MVFlipY = 1; // -> MV Y scale = +0.5*H
float MVScaleMult = 1.f;
int32_t JitterFlipX = 0; // jitter X = -clipX*0.5*W
int32_t JitterFlipY = 1; // jitter Y = +clipY*0.5*H (removes shimmer)
int32_t HaltonJitter = 1; // Halton (2, 3) jitter while SR runs (else the game's vanilla correlated multi-jittered sequence)
int32_t AOOutputSize = 1; // Upscaling: the native AO at the output size (see "RunOutputSizedAOPass")
// The Halton phase count "Fix Native TAA Jitter" gives the game's own TAA. Measured on its resolve (static camera, vs the vanilla 389
// point table), second scene: 4 phases flicker -37%, sharpness +42%; 8 -35%/+13%; 16 -25%/+10%.
int32_t HaltonJitterNativePhases = 4;
#else
constexpr int32_t MVFlipX = 1;
constexpr int32_t MVFlipY = 1;
constexpr float MVScaleMult = 1.f;
constexpr int32_t JitterFlipX = 0;
constexpr int32_t JitterFlipY = 1;
constexpr int32_t HaltonJitter = 1;
constexpr int32_t AOOutputSize = 1;
constexpr int32_t HaltonJitterNativePhases = 4;
#endif

// The FMV YUV to RGB decode into the UI layer: in a frame it drew, the loading present composes the UI layer as a movie (RenoDX's
// MEA mod keys its video flag on the same hash). Set on any context, moved into LumaSettings on the immediate one.
constexpr uint32_t VIDEO_DECODE = 0x7ED07F45;
std::atomic<bool> video_decoded = false;
// The scale from the scene to the tonemap's input (1 = 100 nits), 0 until the first tonemap (see "CaptureExposure"). Render thread only.
float scene_exposure = 0.f;

// Frostbite's "WorldRender" settings container (reflected class WorldRenderSettings, 0x4E0 bytes). Field offsets from its
// TypeInfo field table. The TAA setup reads these every frame and rebuilds its jitter sequence when they change (the engine
// writes fields of this container at runtime itself), so writing them is the engine's own path, no code patch.
constexpr size_t WORLD_RENDER_JITTER_COUNT = 0x2E4; // uint32: sequence length (vanilla 389)
constexpr size_t WORLD_RENDER_POST_SHARPENING_AMOUNT = 0x2E8; // float: the TAA resolve's sharpen, its cb0[19].w (vanilla 0.5)
constexpr size_t WORLD_RENDER_JITTER_USE_CMJ = 0x478; // bool: the jitter table below, else the engine's own Halton (2, 3) from index 0
#if DEVELOPMENT
// DEV permutation census: knobs force engine modes (-1 = the game's), the counters show the engine's values. Enum values = the
// order of the enum member records in the memdump (verified live): PostProcessAAMode None 0, FxaaLow 1, FxaaMedium 2, FxaaHigh 3,
// FxaaCompute 4, FxaaComputeExtreme 5, Smaa1x 6, SmaaT2x 7, TemporalAA 8. (The AO method isn't here: it's GlobalPostProcessSettings,
// container "PostProcess", and the menu's AO quality is the AO preset values, not the method.)
constexpr size_t WORLD_RENDER_POST_PROCESS_ANTIALIASING_MODE = 0x2E0; // enum PostProcessAAMode
int32_t DevEngineAaMode = -1;
int32_t DevEngineResampleMode = -1;
uint32_t DevEngineAaModeValue = 0;
uint32_t DevEngineResampleModeValue = 0;
#endif
struct WorldRenderSettingsValues
{
   uint8_t jitter_use_cmj = 0;
   uint32_t jitter_count = 0;
   float post_sharpening_amount = 0.f;
};

uint8_t* world_render_settings = nullptr; // Render thread only (OnPresent)
WorldRenderSettingsValues world_render_settings_vanilla = {}; // Valid while "world_render_settings" is set
bool world_render_settings_rejected = false; // The container failed the layout check: not this build

// Frostbite's "Render" settings container (reflected class GameRenderSettings, 0x110 bytes): the engine's render scale, applied
// to the whole frame up to the tonemap from the next frame on (no reload). The in-game Resolution Scale writes the scale and
// Custom. While an upscaler draws, Luma's render scale replaces the user's; otherwise the container follows the game.
constexpr size_t RENDER_RESOLUTION_SCALE_GAME = 0x20; // float: the scale, read in Custom mode only
constexpr size_t RENDER_RESOLUTION_SCALE_MODE = 0x2C; // enum: Disabled 0, Auto720p 1, Auto900p 2 (vanilla), Auto1080p 3, Custom 4
// enum: the present's upscale filter. Point 0, Linear 1, Bicubic 2, Lanczos 3, LanczosSeparable 4, BicubicSharp 5 (vanilla),
// BicubicSharpSeparable 6. Upscaling, the present reads an output-sized image at the size it believes is the render size: a
// single bilinear tap at the pixel centre is the only filter that stays 1:1 then.
constexpr size_t RENDER_SCALE_RESAMPLE_MODE = 0x78;
// float nits: the in-game HDR calibration ("HDR10 Peak Value"), the grade LUT's display mapping shoulder (10000 = none). The HDR
// fix rolls off to the display's peak itself, so it holds this at 10000 (else the highlights are compressed twice).
constexpr size_t RENDER_DISPLAY_MAPPING_HDR10_PEAK_LUMA = 0x8C;
constexpr float NO_HDR10_PEAK_NITS = 10000.f;
constexpr int32_t RESOLUTION_SCALE_MODE_CUSTOM = 4;
constexpr int32_t RESAMPLE_MODE_LINEAR = 1;

struct GameRenderSettingsValues
{
   float resolution_scale_game = 1.f;
   int32_t resolution_scale_mode = 0;
   int32_t render_scale_resample_mode = 0;
};

uint8_t* game_render_settings = nullptr; // Render thread only (OnPresent)
GameRenderSettingsValues game_render_settings_vanilla = {}; // The game's own, re-read every present Luma's aren't in
bool game_render_settings_written = false; // Luma's values are in the container
bool game_render_settings_rejected = false; // The container failed the layout check: not this build
float game_hdr10_peak_vanilla = NO_HDR10_PEAK_NITS; // The user's calibration, kept while Luma's is in
bool game_hdr10_peak_written = false; // Luma's peak is in the container

// What the hooks did in a frame, for the MCP "luma_dev_values" tool ("last" = the last complete frame). Immediate context only.
struct FrameCounters
{
   uint32_t taa_resolves = 0; // Hooked TAA resolve dispatches
   uint32_t dof_resolves = 0; // DOF variant: native resolve run first, then SR
   uint32_t camera_gbuffer = 0; // Camera captured at the gbuffer VS
   uint32_t camera_scene_vs = 0; // Camera captured at another scene VS (main menu), keyed to the scene size
   uint32_t camera_probe = 0; // Camera found by the fallback probe at the resolve
   uint32_t camera_misses = 0; // No camera at the resolve: native TAA
   uint32_t handoff_cs = 0; // SR output copied through the game's UAVs (copy CS)
   uint32_t handoff_incompatible = 0; // No hand-off into u2 (copy CS not ready, or u2 of another size): native TAA
   uint32_t u2_r11g11b10 = 0; // u2 is r11g11b10_float (the game's alternate "Buffer Format")
   uint32_t sr_draws = 0; // SR drew and replaced the resolve
   uint32_t sr_failures = 0; // Output creation or Draw failed: native TAA
   uint32_t exposure_misses = 0; // No tonemap constants read yet: native TAA
   uint32_t fxaa_draws = 0; // The game's FXAA pass
   uint32_t smaa_draws = 0; // SMAA replaced it
   uint32_t rcas_draws = 0; // RCAS ran (on SMAA's output or the SR tonemap's)
   uint32_t tonemaps_upscaled = 0; // Upscaling: the tonemap drew at the output size from the upscaler's output
   uint32_t motion_blurs_upscaled = 0; // Upscaling: the motion blur gather drew at the output size
   uint32_t post_pass_failures = 0; // Upscaling: a post pass couldn't run at the output size (drawn natively)
   uint32_t dof_composites_upscaled = 0; // Upscaling: the depth of field composite drew at the output size
   uint32_t bloom_pyramids_upscaled = 0; // Upscaling: the bloom pyramid was built at the output size
   uint32_t blooms_upscaled = 0; // Upscaling: the bloom's last upsample drew at the output size
   uint32_t scanner_passes_upscaled = 0; // Upscaling: scanner overlay passes drawn at the output size
   uint32_t post_blurs_upscaled = 0; // Upscaling: separable blurs (see "POST_BLUR_PASSES") drawn at the output size
   uint32_t twin_draws = 0; // Upscaling: unrouted draws into a target Luma drew at the output size, moved to its twin
   uint32_t structure_counts_redirected = 0; // Upscaling: CopyStructureCount read a Luma append buffer
   uint32_t tonemaps_stretched = 0; // Upscaling: the tonemap drew natively (a render-sized pass ran first), stretched at the first read
   uint32_t tonemap_redirects = 0; // Upscaling: draws after the tonemap moved to Luma's output-sized target
   uint32_t ao_output_size_passes = 0; // Upscaling: native AO passes run at the output size
   uint32_t ao_output_size_aborts = 0; // Upscaling: a later AO pass failed, it and the rest skipped (stale AO)
   uint32_t fg_inputs_resolve = 0; // Frame generation's inputs published at the TAA resolve
   uint32_t fg_inputs_motion_blur = 0; // Published at the motion blur (no TAA resolve)
   uint32_t fg_inputs_failures = 0; // The copies failed: no generated frames
   uint32_t fg_cameras = 0; // Published with the camera's matrices
   uint32_t fg_hudless = 0; // The present drawn without its UI layer
};

FrameCounters counters;
FrameCounters last_counters;
std::atomic<uint32_t> deferred_taa_resolves = 0; // In total, on worker threads: SR can't run there, native TAA

// The game engages HDR with NVAPI's legacy "NvAPI_Disp_HdrColorControl", which only reaches the display in exclusive fullscreen. Luma
// presents with the flip model in a borderless window, so DWM would compose the PQ back buffer as sRGB. The call is swallowed and its
// mode becomes the swapchain's DXGI color space at the next present (see "UpdateGameHdr").
namespace NvapiHdr {
constexpr uint32_t HDR_COLOR_CONTROL = 0x351DA224; // nvapi_interface.h
using HdrColorControlFunc = NvAPI_Status(__cdecl*)(NvU32 display_id, NV_HDR_COLOR_DATA* hdr_color_data);
HdrColorControlFunc hdr_color_control_original = nullptr;
safetyhook::InlineHook hook;
std::atomic<int32_t> requested_hdr = -1; // -1 = the game never set it

NvAPI_Status __cdecl HdrColorControlDetour(NvU32 display_id, NV_HDR_COLOR_DATA* hdr_color_data)
{
   if (!hdr_color_data || hdr_color_data->cmd != NV_HDR_CMD_SET)
      return hdr_color_control_original(display_id, hdr_color_data);
   const int32_t hdr = hdr_color_data->hdrMode != NV_HDR_MODE_OFF ? 1 : 0;
   if (requested_hdr.exchange(hdr) != hdr)
      Log::Info("MEA HDR: NvAPI_Disp_HdrColorControl set mode {} (swallowed)", int32_t(hdr_color_data->hdrMode));
   return NVAPI_OK;
}

// Loads nvapi64.dll, absent without an NVIDIA driver
void Install()
{
   const HMODULE nvapi = LoadLibraryW(L"nvapi64.dll");
   const auto query_interface = nvapi ? reinterpret_cast<void*(__cdecl*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
   void* const hdr_color_control = query_interface ? query_interface(HDR_COLOR_CONTROL) : nullptr;
   if (!hdr_color_control)
      return;
   auto created = safetyhook::InlineHook::create(hdr_color_control, &HdrColorControlDetour, safetyhook::InlineHook::StartDisabled);
   if (created)
   {
      hook = std::move(*created);
      hdr_color_control_original = hook.original<HdrColorControlFunc>();
      if (hook.enable())
      {
         Log::Info("MEA HDR: NvAPI_Disp_HdrColorControl hook installed");
         return;
      }
      hook.reset();
   }
   Log::Warning("MEA HDR: NvAPI_Disp_HdrColorControl can't be hooked, the game's HDR won't engage");
}
} // namespace NvapiHdr

// ---- Helpers ----

template <size_t count>
bool Contains(const uint32_t (&hashes)[count], uint32_t hash)
{
   return std::ranges::find(hashes, hash) != std::end(hashes);
}

bool IsTonemap(uint32_t hash)
{
   static const std::unordered_set<uint32_t> hashes(std::begin(TONEMAP), std::end(TONEMAP));
   return hash != 0 && hashes.contains(hash);
}

template <typename T>
T* FindShader(ID3D11Device* device, uint64_t name_hash)
{
   const auto* const live = DB::D3D11::GetShader(device, name_hash);
   return live ? static_cast<T*>(live->object.Get()) : nullptr;
}

// The size of the texture behind a view (0x0 without one)
uint2 GetViewTextureSize(ID3D11View* view)
{
   D3D11_TEXTURE2D_DESC desc = {};
   ComPtr<ID3D11Resource> resource;
   ComPtr<ID3D11Texture2D> texture;
   if (view)
      view->GetResource(&resource);
   if (resource && SUCCEEDED(resource->QueryInterface(IID_PPV_ARGS(&texture))))
      texture->GetDesc(&desc);
   return {desc.Width, desc.Height};
}

// The engine's passes may scissor to the render size
void SetViewportFullscreen(ID3D11DeviceContext* context, uint2 size)
{
   const D3D11_VIEWPORT viewport = {0.f, 0.f, float(size.x), float(size.y), 0.f, 1.f};
   context->RSSetViewports(1, &viewport);
   const D3D11_RECT scissor = {0, 0, LONG(size.x), LONG(size.y)};
   context->RSSetScissorRects(1, &scissor);
}

// "source" over the whole of "target", of any size. False without the shaders.
bool DrawScaled(ID3D11DeviceContext* context, ID3D11SamplerState* sampler, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target)
{
   return Draw::D3D11::DrawFullscreen(context, {.shaders = {.name = "MEA Scale", .vertex_shader = "Scale_VS"_h, .pixel_shader = "Scale_PS"_h}, .source = source, .target = target, .sampler = sampler, .state_mask = Draw::FULL_GRAPHICS});
}

// A fullscreen pass with one of the engine's shaders, or constants and inputs of its own. The caller saves the state.
void DrawPixelPass(ID3D11DeviceContext* context, ID3D11SamplerState* sampler, ID3D11VertexShader* vs, ID3D11PixelShader* ps, ID3D11ShaderResourceView* source, ID3D11RenderTargetView* target, uint2 size)
{
   context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
   context->OMSetDepthStencilState(nullptr, 0);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   context->IASetInputLayout(nullptr);
   context->RSSetState(nullptr);
   SetViewportFullscreen(context, size);
   // The target before the source: D3D11 binds a resource still bound as an output as a null SRV
   context->OMSetRenderTargets(1, &target, nullptr);
   context->PSSetShaderResources(0, 1, &source);
   if (sampler)
      context->PSSetSamplers(0, 1, &sampler);
   context->VSSetShader(vs, nullptr, 0);
   context->PSSetShader(ps, nullptr, 0);
   context->Draw(4, 0);
}

// A texture with a SRV, plus a RTV and/or a UAV when asked. False on any failure (the caller resets what was made).
bool CreateTexture(ID3D11Device* device, DXGI_FORMAT format, uint2 size, UINT bind_flags, ID3D11Texture2D** texture, ID3D11ShaderResourceView** srv,
   ID3D11RenderTargetView** rtv = nullptr, ID3D11UnorderedAccessView** uav = nullptr, UINT array_size = 1)
{
   const CD3D11_TEXTURE2D_DESC desc(format, size.x, size.y, array_size, 1, bind_flags);
   if (FAILED(device->CreateTexture2D(&desc, nullptr, texture)) || FAILED(device->CreateShaderResourceView(*texture, nullptr, srv)))
      return false;
   if (rtv && FAILED(device->CreateRenderTargetView(*texture, nullptr, rtv)))
      return false;
   return !uav || SUCCEEDED(device->CreateUnorderedAccessView(*texture, nullptr, uav));
}

ID3D11DeviceContext1* GetImmediateContext1(ID3D11DeviceContext* immediate_context, GameDeviceData* gd)
{
   if (!gd->immediate_context1)
   {
      ComPtr<ID3D11DeviceContext1> context1;
      if (SUCCEEDED(immediate_context->QueryInterface(IID_PPV_ARGS(&context1))))
      {
         gd->immediate_context1 = context1.Get();
      }
   }
   return gd->immediate_context1;
}

// RCAS on a display-encoded pass (SMAA, or the tonemap under SR): the pass draws into "tex_rcas_input" and RCAS writes the pass' own
// target. False when a piece is missing (shaders still compiling, a failed creation): the pass then draws straight to its target, or
// the image would be lost. True counts as an RCAS use for "IDLE_RELEASE_FRAMES".
bool PrepareRCASInput(ID3D11Device* device, GameDeviceData* gd, uint2 size)
{
   if (RCASSharpness <= 0.f || !DB::HasShader(device, "RCAS_PS"_h))
      return false;
   if (!gd->tex_rcas_input || gd->rcas_input_size != size)
   {
      gd->ReleaseRCAS();
      if (!CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd->tex_rcas_input, &gd->tex_rcas_input_srv, &gd->tex_rcas_input_rtv))
      {
         gd->ReleaseRCAS();
         return false;
      }
      gd->rcas_input_size = size;
   }
   gd->sharpen_frame = gd->frame;
   return true;
}

// ---- The engine's memory: the camera and the settings ----

// The per-view camera CB bound at (cs, slot), read from its cached CPU map pointer: when valid, its jitter, projection and
// near plane go into "gd". Validation: the signature [5] == (0, 0, 0, 1) and [9].z == -1; with "expected_size", [1].xy must
// also match the render size (rejects other views). Without it the signature alone accepts (the gbuffer VS is reliably the
// main view). Caller MUST hold gd->map_cache.mutex (shared is enough).
bool TryStoreCamera(ID3D11DeviceContext1* ctx1, GameDeviceData* gd, bool cs, UINT slot, const uint2* expected_size)
{
   ID3D11Buffer* cb = nullptr;
   UINT fc = 0, nc = 0;
   if (cs)
   {
      ctx1->CSGetConstantBuffers1(slot, 1, &cb, &fc, &nc);
   }
   else
   {
      ctx1->VSGetConstantBuffers1(slot, 1, &cb, &fc, &nc);
   }
   if (!cb)
      return false;
   const uint64_t h = reinterpret_cast<uint64_t>(cb);
   const uint32_t off = fc * 16u;
   cb->Release(); // only the handle is needed, as the map cache key
   for (int i = 0; i < gd->map_cache.count; ++i)
   {
      const auto& rec = gd->map_cache.recs[i];
      if (rec.handle != h || rec.data == nullptr || (uint64_t)off + 160u > rec.size)
         continue; // need [off .. off+10 float4]; nullptr = banned (seen DISCARD-mapped → pointer unsafe)
      const float* r = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(rec.data) + off);
      if (expected_size && (std::abs(r[1 * 4 + 0] - (float)expected_size->x) > 1.f || std::abs(r[1 * 4 + 1] - (float)expected_size->y) > 1.f))
         return false; // [1].xy == res
      if (std::abs(r[5 * 4 + 0]) > 1e-3f || std::abs(r[5 * 4 + 1]) > 1e-3f || std::abs(r[5 * 4 + 2]) > 1e-3f || std::abs(r[5 * 4 + 3] - 1.f) > 1e-3f)
         return false; // [5]==(0,0,0,1)
      if (std::abs(r[9 * 4 + 2] + 1.f) > 1e-2f)
         return false; // [9].z == -1 (reverse-Z m32)
      gd->cam_proj_m11 = r[7 * 4 + 1];
      gd->cam_jitter_clip_x = r[6 * 4 + 2];
      gd->cam_jitter_clip_y = r[7 * 4 + 2];
      gd->cam_near = r[8 * 4 + 3];
      gd->cam_valid_this_frame = true;
      constexpr size_t VIEW_PROJECTION_ROW = 14, POSITION_ROW = 37;
      if (gd->fg_active && (uint64_t)off + (POSITION_ROW + 1) * 16 <= rec.size)
      {
         gd->cam_view.frame = gd->frame;
         std::memcpy(gd->cam_view.view_projection, r + VIEW_PROJECTION_ROW * 4, sizeof(gd->cam_view.view_projection));
         std::memcpy(gd->cam_view.position, r + POSITION_ROW * 4, sizeof(gd->cam_view.position));
      }
      return true;
   }
   return false;
}

GameDeviceData* FindGameData(ID3D11DeviceContext* context)
{
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   const DeviceData* const device_data = Devices::Find(device.Get());
   return device_data ? device_data->game : nullptr;
}

// Caches the CPU map pointer of every large (>= 64 KB) WRITE_NO_OVERWRITE dynamic CB (the ring holding the camera and the
// constants of the AO and post passes Luma rescales among them), deduped by handle: a NO_OVERWRITE allocation stays
// committed, so reading after Unmap is safe. A DISCARD map bans a tracked handle (data = nullptr, record kept): the driver
// may free the old allocation, and a buffer the game ever discard-maps isn't the always-NO_OVERWRITE ring, so caching it
// again would re-arm a use-after-free (the wide camera slot probe crashed on it in menus, where UI CBs are DISCARD-cycled
// every frame). OnResourceDestroyed drops the record, which also lifts the ban for a handle the runtime recycles.
void OnMap(ID3D11DeviceContext* context, ID3D11Resource* resource, UINT, D3D11_MAP type, UINT, D3D11_MAPPED_SUBRESOURCE& mapped)
{
   const bool discard = type == D3D11_MAP_WRITE_DISCARD;
   if (!discard && (type != D3D11_MAP_WRITE_NO_OVERWRITE || !mapped.pData))
      return;
   D3D11_RESOURCE_DIMENSION dimension;
   resource->GetType(&dimension);
   if (dimension != D3D11_RESOURCE_DIMENSION_BUFFER)
      return;
   D3D11_BUFFER_DESC desc;
   static_cast<ID3D11Buffer*>(resource)->GetDesc(&desc);
   // The camera's ring is ~1 MB: small per-draw CBs are skipped
   if (!(desc.BindFlags & D3D11_BIND_CONSTANT_BUFFER) || desc.Usage != D3D11_USAGE_DYNAMIC || desc.ByteWidth < 65536)
      return;
   GameDeviceData* const gd = FindGameData(context);
   if (!gd)
      return;
   auto& cache = gd->map_cache;
   const uint64_t handle = reinterpret_cast<uint64_t>(resource);
   {
      // The ring maps the same pointer every time: nothing to write (nor for a banned handle), and no exclusive lock against
      // the readers
      const std::shared_lock lock(cache.mutex);
      const int32_t i = cache.Find(handle);
      if (i >= 0 && (!cache.recs[i].data || (!discard && cache.recs[i].data == mapped.pData)))
         return;
   }
   const std::unique_lock lock(cache.mutex);
   if (const int32_t i = cache.Find(handle); i >= 0)
   {
      if (discard)
         cache.recs[i].data = nullptr; // Banned until destroyed
      else if (cache.recs[i].data)
         cache.recs[i] = {.handle = handle, .data = mapped.pData, .size = desc.ByteWidth};
      return;
   }
   if (discard)
      return;
   if (cache.count < GameDeviceData::MapCache::MAX_MAPS)
      cache.recs[cache.count++] = {.handle = handle, .data = mapped.pData, .size = desc.ByteWidth};
   else if (!std::exchange(cache.logged_full, true)) // The camera's may be dropped this frame: native TAA
      Log::Warning("MEA: more than {} constant buffer rings, raise MAX_MAPS if the camera capture starts missing", GameDeviceData::MapCache::MAX_MAPS);
}

// Drops the record of a destroyed buffer: its cached map pointer is dead, and the runtime may recycle the handle for a brand-new
// buffer (which must not inherit a stale pointer or a DISCARD ban)
void OnResourceDestroyed(ID3D11Device* device, const ID3D11Resource* resource)
{
   const DeviceData* const device_data = Devices::Find(device);
   if (!device_data || !device_data->game)
      return;
   auto& cache = device_data->game->map_cache;
   const std::unique_lock lock(cache.mutex);
   if (const int32_t i = cache.Find(reinterpret_cast<uint64_t>(resource)); i >= 0)
      cache.recs[i] = cache.recs[--cache.count];
}

// A count copied from an engine append buffer with a Luma twin this frame (the depth of field's sprites, see
// "DrawOutputSizedDoFPass") comes from the twin
bool OnCopyStructureCount(ID3D11DeviceContext* context, ID3D11Buffer* destination, UINT destination_offset, ID3D11UnorderedAccessView* source)
{
   if (!source || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return false; // The twins are the immediate context's
   GameDeviceData* const gd = FindGameData(context);
   if (!gd || gd->output_twins.empty())
      return false;
   ComPtr<ID3D11Resource> engine;
   source->GetResource(&engine);
   const auto* const twin = gd->FindOutputTwinRecord(engine.Get());
   if (!twin || !twin->uav)
      return false;
   D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc;
   twin->uav->GetDesc(&uav_desc);
   if (uav_desc.ViewDimension != D3D11_UAV_DIMENSION_BUFFER)
      return false;
   context->CopyStructureCount(destination, destination_offset, twin->uav.Get());
   ++counters.structure_counts_redirected;
   return true;
}

// An engine clear of a target with a Luma twin this frame clears the twin too (a transient target reused for accumulation)
bool OnClearRenderTargetView(ID3D11DeviceContext* context, ID3D11RenderTargetView* view, const FLOAT color[4])
{
   if (!view || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
      return false;
   GameDeviceData* const gd = FindGameData(context);
   if (!gd || gd->output_twins.empty())
      return false;
   ComPtr<ID3D11Resource> engine;
   view->GetResource(&engine);
   const auto* const twin = gd->FindOutputTwinRecord(engine.Get());
   if (!twin || !twin->luma)
      return false;
   D3D11_RENDER_TARGET_VIEW_DESC desc;
   view->GetDesc(&desc);
   ComPtr<ID3D11Device> device;
   context->GetDevice(&device);
   ComPtr<ID3D11RenderTargetView> twin_view;
   if (SUCCEEDED(device->CreateRenderTargetView(twin->luma.Get(), &desc, &twin_view)))
      context->ClearRenderTargetView(twin_view.Get(), color);
   return false; // The engine's target is cleared as well
}

// An engine settings container by name ("WorldRender", "Render"...), null until the engine made it, or on an unknown build. The
// settings manager and its lookup come from the function that creates "WorldRender": sub rsp, 0x48; mov rcx, [rip+settings_manager];
// lea rdx, [rip+"WorldRender"]; call get_container; test rax, rax; jnz; lea r8d, [rax+0x10]; lea rcx, [rip+?]; mov edx, 0x4E0 (the
// class size)
uint8_t* FindSettingsContainer(const char* name)
{
   using GetContainer = uint8_t* (*)(void* manager, const char* name);

   struct Locator
   {
      void* const* manager = nullptr;
      GetContainer get_container = nullptr;
   };

   static const Locator locator = [] {
      // clang-format off
         constexpr std::array<System::Memory::BytePattern, 40> pattern = {{
            0x48, 0x83, 0xEC, 0x48, 0x48, 0x8B, 0x0D, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0x48, 0x8D, 0x15, System::Memory::ANY, System::Memory::ANY,
            System::Memory::ANY, System::Memory::ANY, 0xE8, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0x48, 0x85, 0xC0, 0x75, 0x6E, 0x44, 0x8D, 0x40, 0x10,
            0x48, 0x8D, 0x0D, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0xBA
         }};
      // clang-format on
      const std::vector<std::byte*> matches = System::Memory::ScanModuleForPattern(pattern);
      if (matches.size() != 1)
         return Locator{};
      const uint8_t* function = reinterpret_cast<const uint8_t*>(matches[0]);
      if (std::memcmp(function + 0x28, "\xE0\x04\x00\x00", 4) != 0)
         return Locator{};
      const auto rip_target = [&](size_t operand, size_t next) { return function + next + *reinterpret_cast<const int32_t*>(function + operand); };
      if (std::strcmp(reinterpret_cast<const char*>(rip_target(0x0E, 0x12)), "WorldRender") != 0)
         return Locator{};
      return Locator{
         .manager = reinterpret_cast<void* const*>(rip_target(0x07, 0x0B)),
         .get_container = reinterpret_cast<GetContainer>(const_cast<uint8_t*>(rip_target(0x13, 0x17))),
      };
   }();
   if (!locator.get_container || *locator.manager == nullptr)
      return nullptr;
   return locator.get_container(*locator.manager, name);
}

// The engine's jitter table, a vector of float2 pixel offsets in [-0.5, 0.5] that it fills with a correlated multi-jittered
// sequence of "TemporalAAJitterCount" points, rebuilt only when the count changes. Found through its lookup, which every
// frame returns table[frame % size]: mov r9, [rip+begin]; mov r8, [rip+end]; mov eax, edx; xor edx, edx; sub r8, r9;
// sar r8, 3; div r8d; mov rax, [r9+rdx*8]; mov [rcx], rax; mov rax, rcx; ret
struct JitterTable
{
   float* const* begin = nullptr;
   float* const* end = nullptr;
};

const JitterTable& FindJitterTable()
{
   static const JitterTable table = [] {
      // clang-format off
         constexpr std::array<System::Memory::BytePattern, 39> pattern = {{
            0x4C, 0x8B, 0x0D, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, 0x4C, 0x8B, 0x05, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY, System::Memory::ANY,
            0x8B, 0xC2, 0x33, 0xD2, 0x4D, 0x2B, 0xC1, 0x49, 0xC1, 0xF8, 0x03, 0x41, 0xF7, 0xF0, 0x49, 0x8B, 0x04, 0xD1, 0x48, 0x89, 0x01, 0x48,
            0x8B, 0xC1, 0xC3
         }};
      // clang-format on
      const std::vector<std::byte*> matches = System::Memory::ScanModuleForPattern(pattern);
      if (matches.size() != 1)
         return JitterTable{};
      const uint8_t* function = reinterpret_cast<const uint8_t*>(matches[0]);
      const auto rip_target = [&](size_t operand, size_t next) { return reinterpret_cast<float* const*>(function + next + *reinterpret_cast<const int32_t*>(function + operand)); };
      return JitterTable{.begin = rip_target(0x03, 0x07), .end = rip_target(0x0A, 0x0E)};
   }();
   return table;
}

void WriteWorldRenderSettings(const WorldRenderSettingsValues& values)
{
   uint8_t* settings = world_render_settings;
   settings[WORLD_RENDER_JITTER_USE_CMJ] = values.jitter_use_cmj;
   std::memcpy(settings + WORLD_RENDER_JITTER_COUNT, &values.jitter_count, sizeof(values.jitter_count));
   std::memcpy(settings + WORLD_RENDER_POST_SHARPENING_AMOUNT, &values.post_sharpening_amount, sizeof(values.post_sharpening_amount));
}

// The game's TAA settings for this frame, from the user's choices: while SR runs, a jitter table of the SR's phase count filled
// with Luma's Halton (2, 3) (DLSS/FSR want one; the vanilla 389 point table isn't, and the engine's own Halton starts at index
// 0, a corner sample with a -0.11 pixel mean in y over 8 phases), and no resolve sharpen when turned off. Vanilla while Luma is off.
void UpdateWorldRenderSettings(ID3D11Device* device, bool enabled, bool sr_active)
{
   if (!world_render_settings)
   {
      if (world_render_settings_rejected)
         return;
      world_render_settings = FindSettingsContainer("WorldRender");
      if (!world_render_settings)
         return;
      WorldRenderSettingsValues vanilla = {.jitter_use_cmj = world_render_settings[WORLD_RENDER_JITTER_USE_CMJ]};
      std::memcpy(&vanilla.jitter_count, world_render_settings + WORLD_RENDER_JITTER_COUNT, sizeof(vanilla.jitter_count));
      std::memcpy(&vanilla.post_sharpening_amount, world_render_settings + WORLD_RENDER_POST_SHARPENING_AMOUNT, sizeof(vanilla.post_sharpening_amount));
      // A layout check: a bool, a sane sequence length and sharpen amount, else this isn't the build the offsets come from
      if (vanilla.jitter_use_cmj > 1 || vanilla.jitter_count == 0 || vanilla.jitter_count > 4096 || !(vanilla.post_sharpening_amount >= 0.f && vanilla.post_sharpening_amount <= 16.f))
      {
         world_render_settings = nullptr;
         world_render_settings_rejected = true;
         Log::Warning("MEA: unknown WorldRender settings layout, the TAA jitter and sharpening stay the game's");
         return;
      }
      world_render_settings_vanilla = vanilla;
   }
   WorldRenderSettingsValues values = world_render_settings_vanilla;
   if (enabled && (sr_active ? HaltonJitter : ImproveTAAJitter))
   {
      values.jitter_use_cmj = 1;
      values.jitter_count = uint32_t(!sr_active ? HaltonJitterNativePhases : (SRJitterPhases > 0 ? SRJitterPhases : std::max(SR::GetJitterPhases(device), 1)));
      // The engine rebuilds the table at the new count during the next frame: the points go in from the present after it
      const JitterTable& table = FindJitterTable();
      if (table.begin && *table.begin && size_t(*table.end - *table.begin) == size_t(values.jitter_count) * 2)
      {
         for (uint32_t i = 0; i < values.jitter_count; ++i)
         {
            (*table.begin)[i * 2] = SR::HaltonSequence(i, 2);
            (*table.begin)[i * 2 + 1] = SR::HaltonSequence(i, 3);
         }
      }
   }
   if (enabled && DisableTAASharpening)
      values.post_sharpening_amount = 0.f;
   WriteWorldRenderSettings(values);
}

GameRenderSettingsValues ReadGameRenderSettings(const uint8_t* settings)
{
   GameRenderSettingsValues values;
   std::memcpy(&values.resolution_scale_game, settings + RENDER_RESOLUTION_SCALE_GAME, sizeof(values.resolution_scale_game));
   std::memcpy(&values.resolution_scale_mode, settings + RENDER_RESOLUTION_SCALE_MODE, sizeof(values.resolution_scale_mode));
   std::memcpy(&values.render_scale_resample_mode, settings + RENDER_SCALE_RESAMPLE_MODE, sizeof(values.render_scale_resample_mode));
   return values;
}

void WriteGameRenderSettings(const GameRenderSettingsValues& values)
{
   std::memcpy(game_render_settings + RENDER_RESOLUTION_SCALE_GAME, &values.resolution_scale_game, sizeof(values.resolution_scale_game));
   std::memcpy(game_render_settings + RENDER_RESOLUTION_SCALE_MODE, &values.resolution_scale_mode, sizeof(values.resolution_scale_mode));
   std::memcpy(game_render_settings + RENDER_SCALE_RESAMPLE_MODE, &values.render_scale_resample_mode, sizeof(values.render_scale_resample_mode));
}

// Luma's render scale while an upscaler draws (it upscales whatever the engine renders below the output size), else the
// game's own settings, put back once
void UpdateGameRenderSettings(bool enabled, bool upscaling)
{
   if (!game_render_settings)
   {
      if (game_render_settings_rejected)
         return;
      game_render_settings = FindSettingsContainer("Render");
      if (!game_render_settings)
         return;
      const GameRenderSettingsValues vanilla = ReadGameRenderSettings(game_render_settings);
      float hdr10_peak = 0.f;
      std::memcpy(&hdr10_peak, game_render_settings + RENDER_DISPLAY_MAPPING_HDR10_PEAK_LUMA, sizeof(hdr10_peak));
      // A layout check: known enums, a sane scale and peak, else this isn't the build the offsets come from
      if (uint32_t(vanilla.resolution_scale_mode) > uint32_t(RESOLUTION_SCALE_MODE_CUSTOM) || uint32_t(vanilla.render_scale_resample_mode) > 6 ||
         !(vanilla.resolution_scale_game > 0.f && vanilla.resolution_scale_game <= 4.f) || !(hdr10_peak >= 1.f && hdr10_peak <= NO_HDR10_PEAK_NITS))
      {
         game_render_settings = nullptr;
         game_render_settings_rejected = true;
         Log::Warning("MEA: unknown Render settings layout, Render Scale and the HDR peak can't apply");
         return;
      }
      Log::Info("MEA HDR: the game's HDR10 peak (calibration) is {} nits", hdr10_peak);
   }

   if (enabled && cb_luma_global_settings.GameSettings.HDRFix != 0.f && cb_luma_global_settings.DisplayMode == HDR)
   {
      // A value other than Luma's is the user's (the game writes it when the calibration slider moves)
      float hdr10_peak = 0.f;
      std::memcpy(&hdr10_peak, game_render_settings + RENDER_DISPLAY_MAPPING_HDR10_PEAK_LUMA, sizeof(hdr10_peak));
      if (hdr10_peak != NO_HDR10_PEAK_NITS)
         game_hdr10_peak_vanilla = hdr10_peak;
      std::memcpy(game_render_settings + RENDER_DISPLAY_MAPPING_HDR10_PEAK_LUMA, &NO_HDR10_PEAK_NITS, sizeof(NO_HDR10_PEAK_NITS));
      game_hdr10_peak_written = true;
   }
   else if (std::exchange(game_hdr10_peak_written, false))
      std::memcpy(game_render_settings + RENDER_DISPLAY_MAPPING_HDR10_PEAK_LUMA, &game_hdr10_peak_vanilla, sizeof(game_hdr10_peak_vanilla));
   if (upscaling)
   {
      WriteGameRenderSettings({.resolution_scale_game = RenderScale, .resolution_scale_mode = RESOLUTION_SCALE_MODE_CUSTOM, .render_scale_resample_mode = RESAMPLE_MODE_LINEAR});
      game_render_settings_written = true;
      return;
   }
   if (std::exchange(game_render_settings_written, false))
      WriteGameRenderSettings(game_render_settings_vanilla);
   game_render_settings_vanilla = ReadGameRenderSettings(game_render_settings);
}

// Camera capture (jitter/near/FOV) at a scene VS draw, once per frame (retries on the next draw if this one's camera map
// hasn't landed). Immediate only keeps "cam_valid_this_frame" single-threaded. Here, not at the compute TAA dispatch: by
// then VS slot 2 holds another view's camera. The gameplay gbuffer VS identifies the main view by hash. Scenes without it
// (the main menu's forward-shaded planet) bind the same per-view CB at VS b2: any draw whose b2 passes the layout
// signature with [1].xy = the last resolve's scene size is the main view (shadow and half-res views have their own sizes).
void CaptureCamera(ID3D11DeviceContext* context, GameDeviceData* gd, uint32_t vertex_hash)
{
   const bool gbuffer = vertex_hash == GBUFFER_VS_A || vertex_hash == GBUFFER_VS_B;
   if (!gbuffer && gd->scene_size.x == 0)
      return;
   ID3D11DeviceContext1* const context1 = GetImmediateContext1(context, gd);
   if (!context1)
      return;
   const std::shared_lock lock(gd->map_cache.mutex);
   // Signature-only at the gbuffer VS (the hash identifies the main view), else keyed to the scene size
   if (!TryStoreCamera(context1, gd, false, 2, gbuffer ? nullptr : &gd->scene_size))
      return;
   ++(gbuffer ? counters.camera_gbuffer : counters.camera_scene_vs);
}

// "scene_depth", captured at its writer (its readers vary with the settings). Immediate only, as the passes that read it: a
// capture recorded on a worker thread would race them.
void CaptureLinearDepth(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd)
{
   ComPtr<ID3D11RenderTargetView> depth_rtv;
   context->OMGetRenderTargets(1, &depth_rtv, nullptr);
   if (!depth_rtv)
      return;
   D3D11_RENDER_TARGET_VIEW_DESC depth_rtv_desc = {};
   depth_rtv->GetDesc(&depth_rtv_desc);
   if (depth_rtv_desc.Format != DXGI_FORMAT_R32_FLOAT || depth_rtv_desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D)
      return;
   // A smaller view's this frame doesn't replace the scene's (a 1920x1080 secondary camera after the 4K scene, live 2026-10-05:
   // SMAA, at the end of the frame, lost its predication to the size check)
   if (gd->scene_depth_frame == gd->frame && gd->srv_scene_depth &&
      GetViewTextureSize(depth_rtv.Get()).x < GetViewTextureSize(gd->srv_scene_depth.Get()).x)
      return;
   ComPtr<ID3D11Resource> depth_resource;
   depth_rtv->GetResource(&depth_resource);
   if (depth_resource.Get() != gd->scene_depth.Get())
   {
      gd->srv_scene_depth.Reset();
      gd->scene_depth = depth_resource;
      const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT, depth_rtv_desc.Texture2D.MipSlice, 1);
      device->CreateShaderResourceView(depth_resource.Get(), &srv_desc, &gd->srv_scene_depth);
   }
   gd->scene_depth_frame = gd->frame;
}

// ---- Anti-aliasing ----

bool EnsurePostConstants(ID3D11Device* device, GameDeviceData* gd)
{
   if (gd->post_cb)
      return true;
   const CD3D11_BUFFER_DESC cb_desc(POST_MAX_ROWS * 16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
   return SUCCEEDED(device->CreateBuffer(&cb_desc, nullptr, &gd->post_cb));
}

bool UploadPostConstants(ID3D11DeviceContext* context, GameDeviceData* gd, const float (*rows)[4])
{
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (FAILED(context->Map(gd->post_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return false;
   std::memcpy(mapped.pData, rows, POST_MAX_ROWS * 16);
   context->Unmap(gd->post_cb.Get(), 0);
   return true;
}

// The FXAA pass (in-game FXAA AA mode) replaced with SMAA (with predication, then RCAS when on). Mutually exclusive with the
// TAA path: FXAA mode has no TAA dispatch, and vice versa.
DrawResult ReplaceFXAAWithSMAA(const Call& call, GameDeviceData* gd)
{
   ID3D11Device* const device = call.device;
   ID3D11DeviceContext* const context = call.context;
   ComPtr<ID3D11ShaderResourceView> srv_color;
   context->PSGetShaderResources(0, 1, &srv_color); // t0 = display-encoded color
   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr); // output (separate resource)
   // The real RTV size (not the swapchain's): it follows the in-game Resolution Scale
   const uint2 size = GetViewTextureSize(rtv.Get());
   if (!srv_color || size.x == 0 || size.y == 0)
      return DrawResult::None;
   gd->smaa_frame = gd->frame;

   // The CS maps texels 1:1, so the depth must be this frame's and of the FXAA target's size
   auto* const predication_cs = FindShader<ID3D11ComputeShader>(device, "MEA_DepthExtract"_h);
   bool predication = SMAAPredication && predication_cs && gd->srv_scene_depth && gd->scene_depth_frame == gd->frame && GetViewTextureSize(gd->srv_scene_depth.Get()) == size && EnsurePostConstants(device, gd);
   if (predication && (!gd->predication || gd->predication_size != size))
   {
      gd->ReleasePredication();
      predication = CreateTexture(device, DXGI_FORMAT_R16_FLOAT, size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd->predication, &gd->predication_srv, nullptr, &gd->predication_uav);
      gd->predication_size = size;
      if (!predication)
         gd->ReleasePredication();
   }
   const float rows[POST_MAX_ROWS][4] = {{SMAAPredTolerance}};
   predication = predication && UploadPostConstants(context, gd, rows);

   // With sharpening on, SMAA renders into "tex_rcas_input" and RCAS writes the final RTV
   const bool sharpen = PrepareRCASInput(device, gd, size);

   // Linear view depth -> plane-deviation edge-ness (R16F); see Luma_MEA_DepthExtract.hlsl
   if (predication)
   {
      Draw::D3D11::StateStack predication_state{.mask = Draw::COMPUTE};
      Draw::D3D11::Save(context, predication_state);
      context->CSSetShaderResources(0, 1, gd->srv_scene_depth.GetAddressOf());
      context->CSSetUnorderedAccessViews(0, 1, gd->predication_uav.GetAddressOf(), nullptr);
      context->CSSetConstantBuffers(0, 1, gd->post_cb.GetAddressOf());
      context->CSSetShader(predication_cs, nullptr, 0);
      context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
      Draw::D3D11::Restore(context, predication_state);
   }

   // The FXAA input is already display-encoded: the edges are found on it as it is
   if (!Effects::SMAA::D3D11::Draw(context, srv_color.Get(), sharpen ? gd->tex_rcas_input_rtv.Get() : rtv.Get(), {.area_texture = Effects::SMAA::AreaTexture::SharpU}, nullptr, predication ? gd->predication_srv.Get() : nullptr))
      return DrawResult::None;
   ++counters.smaa_draws;
   if (sharpen)
   {
      ++counters.rcas_draws;
      Effects::RCAS::D3D11::Draw(context, gd->tex_rcas_input_srv.Get(), rtv.Get(), RCASSharpness);
   }
   return DrawResult::Replaced;
}

// RCAS on top of SR, on the tonemap's output (see "TONEMAP"): the tonemap draws into RCAS's input (RT1, the FXAA luma, stays the
// game's), then RCAS writes the tonemap's own target
DrawResult DrawTonemapWithRCAS(const Call& call, GameDeviceData* gd, const DrawFunction& original_draw)
{
   constexpr UINT TARGETS = D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT;
   ID3D11DeviceContext* const context = call.context;
   ComPtr<ID3D11RenderTargetView> rtvs[TARGETS];
   ComPtr<ID3D11DepthStencilView> dsv;
   context->OMGetRenderTargets(TARGETS, rtvs[0].GetAddressOf(), &dsv);
   const uint2 size = GetViewTextureSize(rtvs[0].Get());
   if (size.x == 0 || size.y == 0 || !PrepareRCASInput(call.device, gd, size))
      return DrawResult::None;
   ID3D11RenderTargetView* tonemap_rtvs[TARGETS] = {gd->tex_rcas_input_rtv.Get()};
   for (UINT i = 1; i < TARGETS; i++)
      tonemap_rtvs[i] = rtvs[i].Get();
   context->OMSetRenderTargets(TARGETS, tonemap_rtvs, dsv.Get());
   original_draw();
   context->OMSetRenderTargets(TARGETS, rtvs[0].GetAddressOf(), dsv.Get());
   ++counters.rcas_draws;
   Effects::RCAS::D3D11::Draw(context, gd->tex_rcas_input_srv.Get(), rtvs[0].Get(), RCASSharpness);
   return DrawResult::Replaced;
}

// ---- Upscaling: the passes after the upscaler at the output size ----

// Luma's output-sized stand-in for the engine's tonemap target, in its format
bool EnsureUpscaledScene(ID3D11Device* device, GameDeviceData* gd, uint2 size, DXGI_FORMAT format)
{
   if (gd->upscaled_scene)
   {
      D3D11_TEXTURE2D_DESC desc;
      gd->upscaled_scene->GetDesc(&desc);
      if (desc.Width == size.x && desc.Height == size.y && desc.Format == format)
         return true;
   }
   gd->ReleaseUpscaledScene();
   if (CreateTexture(device, format, size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd->upscaled_scene, &gd->upscaled_scene_srv, &gd->upscaled_scene_rtv))
      return true;
   gd->ReleaseUpscaledScene();
   return false;
}

struct OutputTargetOptions
{
   UINT array_size = 1;
   bool unordered_access = false;
   bool clear = true; // False when a full overwrite follows
};

// A pooled target for this frame (see "output_targets"): an unused one of that description, else an unused one recreated (the
// pool never outgrows a frame's need), else a new one. Cleared to 0 by default: the passes that accumulate into it expect the
// engine's clear.
GameDeviceData::PooledTarget* AcquireOutputTarget(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd,
   DXGI_FORMAT format, uint2 size, const OutputTargetOptions& options = {})
{
   const UINT array_size = options.array_size;
   const bool unordered_access = options.unordered_access;
   GameDeviceData::PooledTarget* spare = nullptr;
   GameDeviceData::PooledTarget* found = nullptr;
   for (auto& target : gd->output_targets)
   {
      if (target.in_use)
         continue;
      D3D11_TEXTURE2D_DESC desc;
      target.texture->GetDesc(&desc);
      if (desc.Format == format && desc.Width == size.x && desc.Height == size.y && desc.ArraySize == array_size && (!unordered_access || target.uav))
      {
         found = &target;
         break;
      }
      spare = &target;
   }
   if (!found)
   {
      found = (spare ? spare : &gd->output_targets.emplace_back());
      *found = {};
      const UINT bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | (unordered_access ? D3D11_BIND_UNORDERED_ACCESS : 0);
      if (!CreateTexture(device, format, size, bind_flags, &found->texture, &found->srv, &found->rtv, unordered_access ? found->uav.ReleaseAndGetAddressOf() : nullptr, array_size))
      {
         *found = {};
         return nullptr;
      }
   }
   found->in_use = true;
   if (options.clear)
   {
      constexpr FLOAT black[4] = {};
      context->ClearRenderTargetView(found->rtv.Get(), black);
   }
   return found;
}

// A pooled structured buffer for this frame (see "output_buffers") of "elements" elements of "stride" bytes, its UAV with the
// engine's append / counter flags
GameDeviceData::PooledBuffer* AcquireOutputBuffer(ID3D11Device* device, GameDeviceData* gd, UINT elements, UINT stride, UINT uav_flags)
{
   GameDeviceData::PooledBuffer* spare = nullptr;
   for (auto& buffer : gd->output_buffers)
   {
      if (buffer.in_use)
         continue;
      D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc;
      buffer.uav->GetDesc(&uav_desc);
      if (buffer.elements == elements && uav_desc.Buffer.Flags == uav_flags)
      {
         buffer.in_use = true;
         return &buffer;
      }
      spare = &buffer;
   }
   GameDeviceData::PooledBuffer* const created = (spare ? spare : &gd->output_buffers.emplace_back());
   *created = {};
   const CD3D11_BUFFER_DESC desc(elements * stride, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride);
   const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_BUFFER, DXGI_FORMAT_UNKNOWN, 0, elements);
   const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc(D3D11_UAV_DIMENSION_BUFFER, DXGI_FORMAT_UNKNOWN, 0, elements, 0, uav_flags);
   if (FAILED(device->CreateBuffer(&desc, nullptr, &created->buffer)) || FAILED(device->CreateShaderResourceView(created->buffer.Get(), &srv_desc, &created->srv)) ||
      FAILED(device->CreateUnorderedAccessView(created->buffer.Get(), &uav_desc, &created->uav)))
   {
      *created = {};
      return nullptr;
   }
   created->elements = elements;
   created->in_use = true;
   return created;
}

// The output-sized twin of an engine render target, as a view like the engine's (an array slice too): the existing twin when an
// earlier pass drew into it this frame (the depth of field's layers accumulate) and it has that size, else a new cleared one
ComPtr<ID3D11RenderTargetView> GetOutputTargetView(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd,
   ID3D11RenderTargetView* engine_rtv, uint2 size)
{
   ComPtr<ID3D11Resource> engine;
   engine_rtv->GetResource(&engine);
   D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
   engine_rtv->GetDesc(&rtv_desc);
   ID3D11Resource* luma = nullptr;
   if (auto* twin = gd->FindOutputTwinRecord(engine.Get()); twin && twin->luma)
   {
      D3D11_TEXTURE2D_DESC twin_desc;
      static_cast<ID3D11Texture2D*>(twin->luma.Get())->GetDesc(&twin_desc);
      if (twin_desc.Width == size.x && twin_desc.Height == size.y)
      {
         luma = twin->luma.Get();
         twin->engine_current = false; // Drawn into again: the engine's copy, if restored, is behind
      }
   }
   if (!luma)
   {
      D3D11_TEXTURE2D_DESC engine_desc;
      static_cast<ID3D11Texture2D*>(engine.Get())->GetDesc(&engine_desc);
      auto* const target = AcquireOutputTarget(device, context, gd, rtv_desc.Format, size, {.array_size = engine_desc.ArraySize});
      if (!target)
         return {};
      luma = target->texture.Get();
      gd->output_twins.push_back({.engine = engine.Get(), .srv = target->srv.Get(), .luma = luma});
   }
   ComPtr<ID3D11RenderTargetView> view;
   device->CreateRenderTargetView(luma, &rtv_desc, &view);
   return view;
}

// The first "row_count" rows of a pass's b0: a window of the engine's dynamic ring, read through its CPU map pointer
bool ReadEngineConstants(ID3D11DeviceContext1* context1, GameDeviceData* gd, bool pixel, float (*rows)[4], UINT row_count)
{
   ComPtr<ID3D11Buffer> engine_cb;
   UINT first_constant = 0;
   UINT num_constants = 0;
   if (pixel)
   {
      context1->PSGetConstantBuffers1(0, 1, &engine_cb, &first_constant, &num_constants);
   }
   else
   {
      context1->CSGetConstantBuffers1(0, 1, &engine_cb, &first_constant, &num_constants);
   }
   if (!engine_cb)
      return false;
   const uint64_t engine_cb_handle = reinterpret_cast<uint64_t>(engine_cb.Get()); // The map cache key
   const std::shared_lock lock(gd->map_cache.mutex);
   const int i = gd->map_cache.Find(engine_cb_handle);
   if (i < 0 || gd->map_cache.recs[i].data == nullptr || uint64_t(first_constant + row_count) * 16 > gd->map_cache.recs[i].size)
      return false;
   std::memcpy(rows, reinterpret_cast<const uint8_t*>(gd->map_cache.recs[i].data) + first_constant * 16, row_count * 16);
   return true;
}

// A render-sized input made before the upscaler (depth, motion vectors) point stretched to the output size (NVIDIA: nearest), as
// its twin. Depth views (typeless with an X8 part) aren't renderable: their twin is r32 float.
ID3D11ShaderResourceView* GetStretchedTwin(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd,
   ID3D11ShaderResourceView* engine_srv, uint2 output_size)
{
   ComPtr<ID3D11Resource> resource;
   engine_srv->GetResource(&resource);
   D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc;
   engine_srv->GetDesc(&srv_desc);
   UINT support = 0;
   const bool renderable = SUCCEEDED(device->CheckFormatSupport(srv_desc.Format, &support)) && (support & D3D11_FORMAT_SUPPORT_RENDER_TARGET) != 0;
   auto* const stretched = AcquireOutputTarget(device, context, gd, renderable ? srv_desc.Format : DXGI_FORMAT_R32_FLOAT, output_size, {.clear = false});
   if (!stretched || !DrawScaled(context, gd->point_clamp.Get(), engine_srv, stretched->rtv.Get()))
      return nullptr;
   gd->output_twins.push_back({.engine = resource.Get(), .srv = stretched->srv.Get(), .luma = stretched->texture.Get(), .engine_current = true});
   return stretched->srv.Get();
}

// The upscalers' exposure: the tonemap multiplies the scene by c5.xyz, then encodes it to PQ with 1 as 100 nits (or the SDR shaping), the
// same row in all its permutations. The engine computes it on the CPU from its eye adaptation. Read at every tonemap for the next
// frame's upscaler, with Luma's Exposure slider, as the tonemap applies it.
void CaptureExposure(ID3D11DeviceContext* context, GameDeviceData* gd)
{
   ID3D11DeviceContext1* const context1 = GetImmediateContext1(context, gd);
   float rows[6][4];
   if (!context1 || !ReadEngineConstants(context1, gd, true, rows, UINT(std::size(rows))))
      return;
   const float exposure = (rows[5][0] * 0.2126f + rows[5][1] * 0.7152f + rows[5][2] * 0.0722f) * Exposure;
   if (std::isfinite(exposure) && exposure > 0.f)
      scene_exposure = exposure;
}

// The effect sliders on the tonemap, any of its permutations (the same b0 rows in all, from the disassembly): c1.xyz film
// grain, c5.xyz exposure (before the grade LUT), c8.xyz bloom, c11.w vignette strength (pow(saturate(1 - r^2 c11.w), c10.z):
// 0 = none, where scaling the exponent would give log(0) * 0), c12 chromatic aberration (each channel's uv scale around the
// centre, 0.5 = no split). Its draw is wrapped to bind a patched copy of b0 and rebind the engine's after, so whichever
// path draws the tonemap uses it. False at the defaults.
bool WrapTonemapEffects(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, DrawFunction* draw)
{
   if (Exposure == 1.f && BloomIntensity == 1.f && VignetteIntensity == 1.f && FilmGrainIntensity == 1.f && ChromaticAberrationIntensity == 1.f)
      return false;
   ID3D11DeviceContext1* const context1 = GetImmediateContext1(context, gd);
   if (!context1)
      return false;
   ComPtr<ID3D11Buffer> engine_cb;
   UINT first_constant = 0;
   UINT num_constants = 0;
   context1->PSGetConstantBuffers1(0, 1, &engine_cb, &first_constant, &num_constants);
   constexpr UINT row_count = 14; // The widest permutation's
   float rows[row_count][4] = {};
   if (!engine_cb || !ReadEngineConstants(context1, gd, true, rows, row_count))
      return false;
   for (UINT i = 0; i < 3; i++)
   {
      rows[1][i] *= FilmGrainIntensity;
      rows[5][i] *= Exposure;
      rows[8][i] *= BloomIntensity;
   }
   rows[11][3] *= VignetteIntensity;
   for (float& scale : rows[12])
   {
      scale = 0.5f + (scale - 0.5f) * ChromaticAberrationIntensity;
   }
   if (!gd->tonemap_cb)
   {
      const CD3D11_BUFFER_DESC cb_desc(row_count * 16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
      if (FAILED(device->CreateBuffer(&cb_desc, nullptr, &gd->tonemap_cb)))
         return false;
   }
   D3D11_MAPPED_SUBRESOURCE mapped;
   if (FAILED(context->Map(gd->tonemap_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return false;
   std::memcpy(mapped.pData, rows, sizeof(rows));
   context->Unmap(gd->tonemap_cb.Get(), 0);
   // Run within this draw callback, while the engine's buffer is still bound
   *draw = [context1, cb = gd->tonemap_cb.Get(), engine = engine_cb.Get(), first_constant, num_constants, original = std::move(*draw)] {
      context1->PSSetConstantBuffers(0, 1, &cb);
      original();
      context1->PSSetConstantBuffers1(0, 1, &engine, &first_constant, &num_constants);
   };
   return true;
}

uint2 ScaleSize(uint2 size, float ratio)
{
   return {std::max(uint32_t(float(size.x) * ratio + 0.5f), 1u), std::max(uint32_t(float(size.y) * ratio + 0.5f), 1u)};
}

uint2 MipSize(uint2 size, UINT mip)
{
   return {std::max(size.x >> mip, 1u), std::max(size.y >> mip, 1u)};
}

// The header of the post passes' b0, c0 = (W u32, H u32, 1 / W, 1 / H) and c1 = (W u32, H u32, 1 / W, aspect), at the output
// size as the engine's at native. c1 is the pass' thread grid: half the size for the half resolution sprite builds, which
// place a sprite at (id + 0.5) x c1.z x 2 - 1 in NDC (a full-size c1 there squeezes the bokeh into the top left quarter).
void PatchPostHeader(float (*rows)[4], uint2 output_size)
{
   const uint32_t grid_divisor = std::max(uint32_t(std::lround(float(std::bit_cast<uint32_t>(rows[0][0])) / float(std::max(std::bit_cast<uint32_t>(rows[1][0]), 1u)))), 1u);
   const uint2 grid_size = {(output_size.x + grid_divisor - 1) / grid_divisor, (output_size.y + grid_divisor - 1) / grid_divisor};
   rows[0][0] = std::bit_cast<float>(output_size.x);
   rows[0][1] = std::bit_cast<float>(output_size.y);
   rows[0][2] = 1.f / float(output_size.x);
   rows[0][3] = 1.f / float(output_size.y);
   rows[1][0] = std::bit_cast<float>(grid_size.x);
   rows[1][1] = std::bit_cast<float>(grid_size.y);
   rows[1][2] = 1.f / float(grid_size.x);
}

// The scene's depth-stencil (D24S8, D32S8 on AMD: live under Proton 2026-12-08) at the output size (DLSS checklist POST-4: every depth a pass after the upscaler tests), point
// stretched once per frame at its first user (see "Luma_MEA_ResampleDepthStencil"): the depth, then each stencil bit. Later
// passes write into it as they would into the engine's (the scanner's outline marks bit 128).
ID3D11DepthStencilView* GetOutputSizedDepthStencil(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, ID3D11DepthStencilView* engine_dsv, uint2 output_size)
{
   ComPtr<ID3D11Resource> engine;
   engine_dsv->GetResource(&engine);
   if (engine.Get() == gd->output_depth_stencil_engine.Get() && gd->output_depth_stencil_dsv)
      return gd->output_depth_stencil_dsv.Get();
   auto* const scale_vs = FindShader<ID3D11VertexShader>(device, "Scale_VS"_h);
   auto* const resample_ps = FindShader<ID3D11PixelShader>(device, "MEA_ResampleDepthStencil"_h);
   D3D11_TEXTURE2D_DESC engine_desc;
   static_cast<ID3D11Texture2D*>(engine.Get())->GetDesc(&engine_desc);
   const bool d32 = (engine_desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS);
   if (scale_vs == nullptr || resample_ps == nullptr || (engine_desc.Format != DXGI_FORMAT_R24G8_TYPELESS && !d32) || (engine_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
      engine_desc.SampleDesc.Count != 1 || !EnsurePostConstants(device, gd))
      return nullptr;

   D3D11_TEXTURE2D_DESC desc = {};
   if (gd->output_depth_stencil)
   {
      gd->output_depth_stencil->GetDesc(&desc);
   }
   // The engine's format: its depth test precision
   if (desc.Width != output_size.x || desc.Height != output_size.y || desc.Format != engine_desc.Format)
   {
      gd->output_depth_stencil_dsv.Reset();
      gd->output_depth_stencil.Reset();
      const CD3D11_TEXTURE2D_DESC texture_desc(engine_desc.Format, output_size.x, output_size.y, 1, 1, D3D11_BIND_DEPTH_STENCIL);
      const CD3D11_DEPTH_STENCIL_VIEW_DESC dsv_desc(D3D11_DSV_DIMENSION_TEXTURE2D, d32 ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D24_UNORM_S8_UINT);
      if (FAILED(device->CreateTexture2D(&texture_desc, nullptr, &gd->output_depth_stencil)) ||
         FAILED(device->CreateDepthStencilView(gd->output_depth_stencil.Get(), &dsv_desc, &gd->output_depth_stencil_dsv)))
      {
         gd->output_depth_stencil_dsv.Reset();
         gd->output_depth_stencil.Reset();
         return nullptr;
      }
   }
   if (!gd->resample_depth_stencil_states[0])
   {
      for (UINT i = 0; i < std::size(gd->resample_depth_stencil_states); i++)
      {
         CD3D11_DEPTH_STENCIL_DESC state_desc(D3D11_DEFAULT);
         state_desc.DepthFunc = D3D11_COMPARISON_ALWAYS;
         if (i != 0)
         {
            state_desc.DepthEnable = FALSE;
            state_desc.StencilEnable = TRUE;
            state_desc.StencilReadMask = 0;
            state_desc.StencilWriteMask = UINT8(1u << (i - 1));
            state_desc.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
            state_desc.BackFace = state_desc.FrontFace;
         }
         if (FAILED(device->CreateDepthStencilState(&state_desc, &gd->resample_depth_stencil_states[i])))
         {
            gd->resample_depth_stencil_states[0].Reset();
            return nullptr;
         }
      }
   }
   // The stencil reads as .g in both
   const CD3D11_SHADER_RESOURCE_VIEW_DESC depth_desc(D3D11_SRV_DIMENSION_TEXTURE2D, d32 ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R24_UNORM_X8_TYPELESS, 0, 1);
   const CD3D11_SHADER_RESOURCE_VIEW_DESC stencil_desc(D3D11_SRV_DIMENSION_TEXTURE2D, d32 ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : DXGI_FORMAT_X24_TYPELESS_G8_UINT, 0, 1);
   ComPtr<ID3D11ShaderResourceView> depth_srv;
   ComPtr<ID3D11ShaderResourceView> stencil_srv;
   if (FAILED(device->CreateShaderResourceView(engine.Get(), &depth_desc, &depth_srv)) ||
      FAILED(device->CreateShaderResourceView(engine.Get(), &stencil_desc, &stencil_srv)))
      return nullptr;

   Draw::D3D11::StateStack resample_state{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(context, resample_state);
   ID3D11DepthStencilView* const dsv = gd->output_depth_stencil_dsv.Get();
   context->OMSetRenderTargets(0, nullptr, dsv); // The engine's depth leaves the output first: it's an input now
   context->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.f, 0);
   ID3D11ShaderResourceView* const inputs[2] = {depth_srv.Get(), stencil_srv.Get()};
   context->PSSetShaderResources(0, 2, inputs);
   ID3D11Buffer* const cb = gd->post_cb.Get();
   context->PSSetConstantBuffers(0, 1, &cb);
   context->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
   context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
   context->IASetInputLayout(nullptr);
   context->RSSetState(nullptr);
   SetViewportFullscreen(context, output_size);
   context->VSSetShader(scale_vs, nullptr, 0);
   context->PSSetShader(resample_ps, nullptr, 0);
   const uint2 render_size = {engine_desc.Width, engine_desc.Height};
   bool resampled = true;
   for (UINT i = 0; resampled && i < std::size(gd->resample_depth_stencil_states); i++)
   {
      const float rows[POST_MAX_ROWS][4] = {{float(render_size.x) / float(output_size.x),
         float(render_size.y) / float(output_size.y),
         std::bit_cast<float>(i == 0 ? 0u : (1u << (i - 1)))}};
      resampled = UploadPostConstants(context, gd, rows);
      if (resampled)
      {
         context->OMSetDepthStencilState(gd->resample_depth_stencil_states[i].Get(), 0xFF);
         context->Draw(4, 0);
      }
   }
   Draw::D3D11::Restore(context, resample_state);
   if (!resampled)
      return nullptr;
   gd->output_depth_stencil_engine = engine.Get();
   return dsv;
}

// An engine post pixel pass at the output size (NVIDIA: every pass after the upscaler), into its target's twin of "size" (see
// "GetOutputTargetView"). It reads the twins of its inputs; a render-sized input without one is stretched first (see
// "GetStretchedTwin"); a depth or stencil test uses the scene's depth-stencil at the output size (see "GetOutputSizedDepthStencil").
// "patch_constants" gets the first "row_count" rows of its b0 and its inputs' sizes; 0 rows keeps the engine's constants (size
// agnostic passes).
bool DrawOutputSizedPostPass(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd,
   const DrawFunction& original_draw, uint2 size, UINT row_count = 0, const std::function<void(float (*rows)[4], const uint2* input_sizes)>& patch_constants = {})
{
   ID3D11DeviceContext1* const context1 = GetImmediateContext1(context, gd);
   ComPtr<ID3D11RenderTargetView> rtv;
   ComPtr<ID3D11DepthStencilView> engine_dsv;
   context->OMGetRenderTargets(1, &rtv, &engine_dsv);
   float rows[POST_MAX_ROWS][4] = {};
   // The Scale shaders stretch inputs and downscale results into the engine's targets: no chain without them
   if (!context1 || !DB::HasShader(device, "Scale_VS"_h) || !DB::HasShader(device, "Scale_PS"_h) || !rtv || row_count > POST_MAX_ROWS || (row_count != 0 && !ReadEngineConstants(context1, gd, true, rows, row_count)) ||
      !EnsurePostConstants(device, gd))
      return false;

   const uint2 render_size = gd->render_size;
   const uint2 output_size = gd->output_size;
   constexpr UINT input_count = POST_MAX_INPUTS;
   ComPtr<ID3D11ShaderResourceView> srvs[input_count];
   context->PSGetShaderResources(0, input_count, srvs[0].GetAddressOf());
   ID3D11ShaderResourceView* inputs[input_count] = {};
   uint2 input_sizes[input_count] = {};
   for (UINT i = 0; i < input_count; i++)
   {
      if (!srvs[i])
         continue;
      ComPtr<ID3D11Resource> resource;
      srvs[i]->GetResource(&resource);
      ID3D11ShaderResourceView* input = gd->FindOutputTwin(resource.Get());
      if (!input && GetViewTextureSize(srvs[i].Get()) == render_size)
      {
         input = GetStretchedTwin(device, context, gd, srvs[i].Get(), output_size);
         if (!input)
            return false;
      }
      inputs[i] = (input ? input : srvs[i].Get());
      input_sizes[i] = GetViewTextureSize(inputs[i]);
   }

   const ComPtr<ID3D11RenderTargetView> target = GetOutputTargetView(device, context, gd, rtv.Get(), size);
   if (!target)
      return false;
   ID3D11DepthStencilView* depth_stencil = nullptr;
   if (engine_dsv)
   {
      ComPtr<ID3D11DepthStencilState> depth_stencil_state;
      UINT stencil_ref = 0;
      context->OMGetDepthStencilState(&depth_stencil_state, &stencil_ref);
      D3D11_DEPTH_STENCIL_DESC depth_stencil_desc = {};
      if (depth_stencil_state)
      {
         depth_stencil_state->GetDesc(&depth_stencil_desc);
      }
      if (depth_stencil_desc.DepthEnable || depth_stencil_desc.StencilEnable)
      {
         depth_stencil = (size == output_size ? GetOutputSizedDepthStencil(device, context, gd, engine_dsv.Get(), output_size) : nullptr);
         if (!depth_stencil)
            return false;
      }
   }
   if (row_count != 0)
   {
      patch_constants(rows, input_sizes);
      if (!UploadPostConstants(context, gd, rows))
         return false;
   }

   Draw::D3D11::StateStack pass_state{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(context, pass_state);
   if (row_count != 0)
   {
      // PS only: the VS reads none, or its own (the bloom's: its target's texel size, its triangles still cover the viewport)
      ID3D11Buffer* const cb = gd->post_cb.Get();
      context->PSSetConstantBuffers(0, 1, &cb);
   }
   context->PSSetShaderResources(0, input_count, inputs);
   ID3D11RenderTargetView* const target_view = target.Get();
   context->OMSetRenderTargets(1, &target_view, depth_stencil);
   SetViewportFullscreen(context, size);
   const D3D11_RECT scissor = {0, 0, LONG(size.x), LONG(size.y)}; // The engine's passes may scissor to the render size
   context->RSSetScissorRects(1, &scissor);
   original_draw();
   Draw::D3D11::Restore(context, pass_state);
   return true;
}

// A pass's output-sized result also downscaled into its engine target, for the passes that still read it at the render size by
// UV: the engine's own bloom chain, the fallback when Luma's can't run (see "BuildOutputSizedBloom")
void DownscaleIntoEngineTarget(ID3D11DeviceContext* context, GameDeviceData* gd, ID3D11RenderTargetView* engine_rtv)
{
   ComPtr<ID3D11Resource> engine;
   engine_rtv->GetResource(&engine);
   auto* const twin = gd->FindOutputTwinRecord(engine.Get());
   if (twin && DrawScaled(context, gd->linear_clamp.Get(), twin->srv.Get(), engine_rtv))
   {
      twin->engine_current = true;
   }
}

// A pass about to draw natively while upscaling (a fallback, or one no route knows): its inputs Luma drew at the output size in
// place of the engine (twins whose engine texture isn't current) are scaled into their engine textures first, once. A plain render
// target by "DownscaleIntoEngineTarget"; an array (the depth of field's far layers) slice by slice, and a texture that can't be a
// render target through its UAV (see "Luma_MEA_ScaleArray"). Append buffers can't be restored.
void RestoreEngineInputs(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, bool compute)
{
   if (std::none_of(gd->output_twins.begin(), gd->output_twins.end(), [](const GameDeviceData::OutputTwin& twin) { return twin.luma && !twin.engine_current; }))
      return;
   constexpr UINT input_count = POST_MAX_INPUTS;
   ComPtr<ID3D11ShaderResourceView> srvs[input_count];
   if (compute)
   {
      context->CSGetShaderResources(0, input_count, srvs[0].GetAddressOf());
   }
   else
   {
      context->PSGetShaderResources(0, input_count, srvs[0].GetAddressOf());
   }
   auto* const scale_vs = FindShader<ID3D11VertexShader>(device, "Scale_VS"_h);
   auto* const scale_array_ps = FindShader<ID3D11PixelShader>(device, "MEA_ScaleArray_PS"_h);
   auto* const scale_array_cs = FindShader<ID3D11ComputeShader>(device, "MEA_ScaleArray_CS"_h);
   // Binding an engine texture as a target unbinds it from the pass' inputs: both stages are restored after
   std::optional<Draw::D3D11::StateStack> graphics_state;
   std::optional<Draw::D3D11::StateStack> compute_state;
   for (const auto& srv : srvs)
   {
      if (!srv)
         continue;
      ComPtr<ID3D11Resource> resource;
      srv->GetResource(&resource);
      auto* const twin = gd->FindOutputTwinRecord(resource.Get());
      if (!twin || !twin->luma || twin->engine_current)
         continue;
      D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc;
      srv->GetDesc(&srv_desc);
      const bool array = (srv_desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY);
      if (!array && srv_desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
         continue; // A buffer (the sprites' append buffers)
      D3D11_TEXTURE2D_DESC desc;
      static_cast<ID3D11Texture2D*>(resource.Get())->GetDesc(&desc);
      const bool render_target = (desc.BindFlags & D3D11_BIND_RENDER_TARGET) != 0;
      if (!graphics_state)
      {
         Draw::D3D11::Save(context, graphics_state.emplace(Draw::D3D11::StateStack{.mask = Draw::FULL_GRAPHICS}));
         Draw::D3D11::Save(context, compute_state.emplace(Draw::D3D11::StateStack{.mask = Draw::COMPUTE}));
      }
      const UINT mip = (array ? srv_desc.Texture2DArray.MostDetailedMip : srv_desc.Texture2D.MostDetailedMip);
      if (!array && render_target)
      {
         const CD3D11_RENDER_TARGET_VIEW_DESC rtv_desc(D3D11_RTV_DIMENSION_TEXTURE2D, srv_desc.Format, mip);
         ComPtr<ID3D11RenderTargetView> rtv;
         if (SUCCEEDED(device->CreateRenderTargetView(resource.Get(), &rtv_desc, &rtv)))
         {
            DownscaleIntoEngineTarget(context, gd, rtv.Get());
         }
         continue;
      }
      // Slice by slice (one for a plain texture viewed as an array)
      D3D11_SHADER_RESOURCE_VIEW_DESC twin_srv_desc;
      twin->srv->GetDesc(&twin_srv_desc);
      const uint2 size = MipSize({desc.Width, desc.Height}, mip);
      const UINT first_slice = (array ? srv_desc.Texture2DArray.FirstArraySlice : 0);
      const UINT slice_count = (array ? srv_desc.Texture2DArray.ArraySize : 1);
      bool restored = scale_vs != nullptr && scale_array_ps != nullptr && scale_array_cs != nullptr && (render_target || (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) != 0) &&
         EnsurePostConstants(device, gd);
      for (UINT slice = first_slice; restored && slice < first_slice + slice_count; slice++)
      {
         const CD3D11_SHADER_RESOURCE_VIEW_DESC slice_srv_desc(D3D11_SRV_DIMENSION_TEXTURE2DARRAY, twin_srv_desc.Format, 0, 1, slice, 1);
         ComPtr<ID3D11ShaderResourceView> source;
         const float rows[POST_MAX_ROWS][4] = {{std::bit_cast<float>(slice),
            0.f,
            float(size.x),
            float(size.y)}};
         restored = SUCCEEDED(device->CreateShaderResourceView(twin->luma.Get(), &slice_srv_desc, &source)) && UploadPostConstants(context, gd, rows);
         if (!restored)
            break;
         ID3D11Buffer* const cb = gd->post_cb.Get();
         ID3D11SamplerState* const sampler = gd->linear_clamp.Get();
         ID3D11ShaderResourceView* const source_view = source.Get();
         if (render_target)
         {
            const CD3D11_RENDER_TARGET_VIEW_DESC rtv_desc(D3D11_RTV_DIMENSION_TEXTURE2DARRAY, srv_desc.Format, mip, slice, 1);
            ComPtr<ID3D11RenderTargetView> rtv;
            restored = SUCCEEDED(device->CreateRenderTargetView(resource.Get(), &rtv_desc, &rtv));
            if (!restored)
               break;
            context->PSSetConstantBuffers(0, 1, &cb);
            DrawPixelPass(context, sampler, scale_vs, scale_array_ps, source_view,
               rtv.Get(), size);
         }
         else
         {
            const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc(D3D11_UAV_DIMENSION_TEXTURE2DARRAY, srv_desc.Format, mip, slice, 1);
            ComPtr<ID3D11UnorderedAccessView> uav;
            restored = SUCCEEDED(device->CreateUnorderedAccessView(resource.Get(), &uav_desc, &uav));
            if (!restored)
               break;
            ID3D11UnorderedAccessView* const no_uav = nullptr;
            context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr); // UAV first: an SRV still bound as UAV gets nulled
            context->CSSetShader(scale_array_cs, nullptr, 0);
            context->CSSetConstantBuffers(0, 1, &cb);
            context->CSSetSamplers(0, 1, &sampler);
            context->CSSetShaderResources(0, 1, &source_view);
            ID3D11UnorderedAccessView* const target_view = uav.Get();
            context->CSSetUnorderedAccessViews(0, 1, &target_view, nullptr);
            context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
            ID3D11ShaderResourceView* const no_srv = nullptr;
            context->CSSetShaderResources(0, 1, &no_srv);
            context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr);
         }
      }
      twin->engine_current = restored;
   }
   if (graphics_state)
   {
      Draw::D3D11::Restore(context, *compute_state);
      Draw::D3D11::Restore(context, *graphics_state);
   }
}

// A post pass failed at the output size while upscaling (DLSS checklist POST-9: no half-redirected chain): it and the rest of the frame's
// post run natively at the render size ("post_fallback"), on engine resources, its inputs restored (see "RestoreEngineInputs"). A
// depth of field failing after its sprite build loses that frame's bokeh (its append buffers can't be restored).
void FallBackToRenderSize(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, bool compute)
{
   ++counters.post_pass_failures;
   gd->post_fallback = true;
   RestoreEngineInputs(device, context, gd, compute);
}

// A motion blur pass while upscaling (see "MOTION_BLUR"), at the output size with its size constants patched.
// The output tiles are the engine's own at the output height, so the blur keeps the native length limit (2 tiles). Engine
// strides at a height h, whatever the aspect (live sweeps 2026-10-05 at 16:9 and 2026-11-11 at 2560x1080): up to 899 one
// stage of h / 36 px (776: 21, 864: 24); from 900 the first stage h / 252 + 1, the second its output height / 36 rounded,
// tile px = their product (1080: 5 x 6, 2160: 9 x 7).
// Constants (from the disassembly): tile passes c0.w motion scale, c1.y stride, c1.z the source texel's area in px, c2.xy
// source size; neighbourhood c0.xy size, c1.x tile px, c1.z tile px squared, c2.xy tile counts; velocity c0.x tile px, c0.zw
// size, c1.x shift; gather c0.y tile px, c2 = (size, tile counts), c1.w velocity shift. The gather's target is also
// downscaled into the engine's for the passes that still read it at the render size (see "DownscaleIntoEngineTarget").
bool DrawOutputSizedMotionBlurPass(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd,
   uint32_t hash, const DrawFunction& original_draw)
{
   const uint2 render_size = gd->render_size;
   const uint2 output_size = gd->output_size;
   if (render_size.y == 0)
      return false;
   const float ratio = float(output_size.y) / float(render_size.y);
   const auto ceil_div = [](uint32_t value, uint32_t divisor) { return (value + divisor - 1) / divisor; };

   // {first stage, second stage}; one stage: {tile px, 1}
   const auto tile_strides = [](uint32_t height) {
      if (const uint32_t tile = height / 36; tile <= 24)
         return uint2{tile, 1u};
      const uint32_t first = height / 252 + 1;
      return uint2{first, ((height + first - 1) / first + 18) / 36};
   };
   const uint2 engine_strides = tile_strides(render_size.y);
   const uint2 output_strides = tile_strides(output_size.y);
   const uint32_t output_tile = output_strides.x * output_strides.y;

   bool drawn = false;
   switch (hash)
   {
   case MB_TILE_COLUMNS_FROM_MV:
   case MB_TILE_ROWS_FROM_MV:
   case MB_TILE_COLUMNS:
   case MB_TILE_ROWS:
   {
      // A column pass reduces x by its stride, a row pass y
      const bool columns = (hash == MB_TILE_COLUMNS_FROM_MV || hash == MB_TILE_COLUMNS);
      ComPtr<ID3D11ShaderResourceView> source_srv;
      context->PSGetShaderResources(0, 1, &source_srv);
      if (!source_srv)
         return false;
      ComPtr<ID3D11Resource> source;
      source_srv->GetResource(&source);
      ID3D11ShaderResourceView* const source_twin = gd->FindOutputTwin(source.Get());
      // The first stage's source is the motion vectors (stretched to the output size by the pass), the second's a twin
      const uint2 source_size = (source_twin ? GetViewTextureSize(source_twin) : output_size);
      uint32_t stride = 0;
      {
         ID3D11DeviceContext1* const context1 = GetImmediateContext1(context, gd);
         float engine_rows[2][4] = {};
         if (!context1 || !ReadEngineConstants(context1, gd, true, engine_rows, 2))
            return false;
         stride = std::bit_cast<uint32_t>(engine_rows[1][1]);
      }
      // The first stage reduces an axis still at the output size (its rows pass is 0xFDCCD82A too)
      const bool first_stage = (columns ? source_size.x == output_size.x : source_size.y == output_size.y);
      uint32_t output_stride = 0;
      if (first_stage && stride == engine_strides.x)
      {
         // The engine's single stage stays one at the output size, with the output's whole tile
         output_stride = (engine_strides.y == 1 ? output_tile : output_strides.x);
      }
      else if (!first_stage && stride == engine_strides.y)
      {
         output_stride = output_strides.y;
      }
      if (output_stride == 0)
      {
         FallBackToRenderSize(device, context, gd, false); // Not the measured formula
         return false;
      }
      if (first_stage)
      {
         gd->mb_stride = stride;
         gd->mb_output_stride = output_stride;
      }
      // The source texel's px per axis (1, the first stage's stride, the tile) at the output over the engine's: c1.z is its area
      const auto texel_scale = [&](uint32_t source, uint32_t full) {
         if (source == full)
            return 1.f;
         if (source == ceil_div(full, gd->mb_output_stride))
            return float(gd->mb_output_stride) / float(std::max(gd->mb_stride, 1u));
         return float(output_tile) / float(engine_strides.x * engine_strides.y);
      };
      const float variance_scale = texel_scale(source_size.x, output_size.x) * texel_scale(source_size.y, output_size.y);
      const uint2 size = (columns ? uint2{ceil_div(source_size.x, output_stride), source_size.y} : uint2{source_size.x, ceil_div(source_size.y, output_stride)});
      drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, size, 3, [&](float (*cb)[4], const uint2* input_sizes) {
               cb[1][1] = std::bit_cast<float>(output_stride);
               cb[1][2] *= variance_scale;
               cb[2][0] = float(input_sizes[0].x);
               cb[2][1] = float(input_sizes[0].y); });
      break;
   }
   case MB_TILE_NEIGHBOURHOOD:
   {
      ComPtr<ID3D11ShaderResourceView> tiles_srv;
      context->PSGetShaderResources(0, 1, &tiles_srv);
      if (!tiles_srv)
         return false;
      ComPtr<ID3D11Resource> tiles;
      tiles_srv->GetResource(&tiles);
      ID3D11ShaderResourceView* const tiles_twin = gd->FindOutputTwin(tiles.Get());
      if (!tiles_twin)
         return false;
      drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, GetViewTextureSize(tiles_twin), 3, [&](float (*cb)[4], const uint2* input_sizes) {
               const float tile = float(output_tile);
               cb[1][2] = tile * tile;
               cb[0][0] = float(output_size.x);
               cb[0][1] = float(output_size.y);
               cb[1][0] = tile;
               cb[2][0] = float(input_sizes[0].x);
               cb[2][1] = float(input_sizes[0].y); });
      break;
   }
   case MB_VELOCITY:
   {
      ComPtr<ID3D11RenderTargetView> rtv;
      context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!rtv)
         return false;
      // The velocity buffer is at the size >> c1.x: the same shift at the output size
      const uint2 engine_size = GetViewTextureSize(rtv.Get());
      const uint2 size = ScaleSize(engine_size, ratio);
      drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, size, 2, [&](float (*cb)[4], [[maybe_unused]] const uint2* input_sizes) {
               cb[0][0] = float(output_tile);
               cb[0][2] = float(output_size.x);
               cb[0][3] = float(output_size.y); });
      break;
   }
   default: // The gather
   {
      ComPtr<ID3D11RenderTargetView> rtv;
      context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!rtv)
         return false;
      drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, output_size, 4, [&](float (*cb)[4], const uint2* input_sizes) {
               cb[0][1] = std::bit_cast<float>(output_tile);
               cb[2][0] = float(output_size.x);
               cb[2][1] = float(output_size.y);
               cb[2][2] = float(input_sizes[3].x);
               cb[2][3] = float(input_sizes[3].y); });
      if (!drawn)
         break;
      DownscaleIntoEngineTarget(context, gd, rtv.Get());
      ++counters.motion_blurs_upscaled;
      break;
   }
   }
   if (!drawn)
   {
      FallBackToRenderSize(device, context, gd, false);
   }
   return drawn;
}

// The depth of field's CoC (signed px, the DOF resolve's output) at the output size, in output px: upsampled guided by the depth of
// field's color at both sizes (see "Luma_MEA_ScaleCoC") and scaled by output / render. The twin of the engine's CoC, made by the
// first pass that reads it.
ID3D11ShaderResourceView* GetOutputSizedCoC(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd,
   ID3D11ShaderResourceView* engine_coc, ID3D11ShaderResourceView* render_color, ID3D11ShaderResourceView* output_color, uint2 output_size, float ratio)
{
   ComPtr<ID3D11Resource> engine;
   engine_coc->GetResource(&engine);
   if (ID3D11ShaderResourceView* const twin = gd->FindOutputTwin(engine.Get()))
      return twin;
   auto* const scale_vs = FindShader<ID3D11VertexShader>(device, "Scale_VS"_h);
   auto* const scale_coc_ps = FindShader<ID3D11PixelShader>(device, "MEA_ScaleCoC"_h);
   if (scale_vs == nullptr || scale_coc_ps == nullptr || !EnsurePostConstants(device, gd))
      return nullptr;
   auto* const target = AcquireOutputTarget(device, context, gd, DXGI_FORMAT_R16_FLOAT, output_size, {.clear = false});
   if (!target)
      return nullptr;
   const uint2 render_size = GetViewTextureSize(engine_coc);
   float rows[POST_MAX_ROWS][4] = {{float(render_size.x) / float(output_size.x),
      float(render_size.y) / float(output_size.y),
      ratio}};
   if (!UploadPostConstants(context, gd, rows))
      return nullptr;
   Draw::D3D11::StateStack coc_state{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(context, coc_state);
   ID3D11Buffer* const cb = gd->post_cb.Get();
   context->PSSetConstantBuffers(0, 1, &cb);
   ID3D11ShaderResourceView* const guides[2] = {render_color, output_color};
   context->PSSetShaderResources(1, 2, guides);
   // DrawCustomPixelShader does NOT restore state
   DrawPixelPass(context, nullptr, scale_vs, scale_coc_ps, engine_coc,
      target->rtv.Get(), output_size);
   Draw::D3D11::Restore(context, coc_state);
   gd->output_twins.push_back({.engine = engine.Get(), .srv = target->srv.Get(), .luma = target->texture.Get(), .engine_current = true});
   return target->srv.Get();
}

// A depth of field pass while upscaling (see "DOF_BLUR_PASSES"), at the output size. Every pass binds the same b0 header
// (live, 652x388): c0 = (W u32, H u32, 1 / W, 1 / H), c1 = (W u32, H u32, 1 / W, aspect), c2 = (1, 1, 9, 17: the CoC of the
// half and quarter layers), c3 = (10: the small blur's radius and the sprites' CoC floor, 0, 1: the CoC merge tolerance, 0.2),
// c5 = (8 far layers u32, 2: their CoC step, 3.5, 0.3: their CoC margin). Only the sizes change: at native 4K the engine
// keeps every px constant of 1080p and scales the CoC alone (21.6 vs 10.8 px, live 2026-10-05).
// The sprites go to Luma's append buffers (one element per output pixel, as the engine's per render pixel), whose counts the
// engine's CopyStructureCount reads (see "OnCopyStructureCount"). The bokeh sprites are in NDC: their draws only change targets.
bool DrawOutputSizedDoFPass(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, uint32_t hash, const DrawFunction& original_draw)
{
   const uint2 render_size = gd->render_size;
   const uint2 output_size = gd->output_size;
   if (render_size.y == 0)
      return false;
   const float ratio = float(output_size.y) / float(render_size.y);

   ID3D11DeviceContext1* const context1 = GetImmediateContext1(context, gd);
   if (!context1)
      return false;

   const auto* const blur = std::find_if(std::begin(DOF_BLUR_PASSES), std::end(DOF_BLUR_PASSES), [hash](const DoFBlurPass& pass) { return pass.hash == hash; });
   const auto* const build = std::find_if(std::begin(DOF_SPRITE_BUILD_PASSES), std::end(DOF_SPRITE_BUILD_PASSES), [hash](const DoFSpriteBuildPass& pass) { return pass.hash == hash; });
   const bool blur_pass = blur != std::end(DOF_BLUR_PASSES);
   const bool build_pass = build != std::end(DOF_SPRITE_BUILD_PASSES);

   bool drawn = false;
   if (blur_pass || build_pass || hash == DOF_SPRITE_BIN)
   {
      constexpr UINT srv_count = 12;
      constexpr UINT uav_count = 8;
      ComPtr<ID3D11ShaderResourceView> srvs[srv_count];
      context->CSGetShaderResources(0, srv_count, srvs[0].GetAddressOf());
      ComPtr<ID3D11UnorderedAccessView> uavs[uav_count];
      context->CSGetUnorderedAccessViews(0, uav_count, uavs[0].GetAddressOf());
      float rows[POST_MAX_ROWS][4] = {};
      if (!ReadEngineConstants(context1, gd, false, rows, 6) || !EnsurePostConstants(device, gd))
         return false;

      ID3D11ShaderResourceView* inputs[srv_count] = {};
      for (UINT i = 0; i < srv_count; i++)
      {
         if (!srvs[i])
            continue;
         ComPtr<ID3D11Resource> resource;
         srvs[i]->GetResource(&resource);
         inputs[i] = gd->FindOutputTwin(resource.Get());
         if (!inputs[i] && i == 9 && srvs[0] && inputs[0])
         {
            // The CoC's first reader (the x blur or the build) also reads the color (t0) at both sizes: its upsample guide
            inputs[i] = GetOutputSizedCoC(device, context, gd, srvs[i].Get(), srvs[0].Get(), inputs[0], output_size, ratio);
         }
         else if (!inputs[i] && i != 9 && GetViewTextureSize(srvs[i].Get()) == render_size)
         {
            inputs[i] = GetStretchedTwin(device, context, gd, srvs[i].Get(), output_size); // The half build's depth (t1)
         }
         if (!inputs[i])
            return false; // Every input is this frame's post (color, CoC, the x pass, the sprites) or stretched
      }
      ID3D11UnorderedAccessView* outputs[uav_count] = {};
      UINT initial_counts[uav_count];
      for (UINT i = 0; i < uav_count; i++)
      {
         initial_counts[i] = UINT(-1);
         if (!uavs[i])
            continue;
         outputs[i] = uavs[i].Get(); // The sprite counters (u6) stay the engine's
         D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc;
         uavs[i]->GetDesc(&uav_desc);
         ComPtr<ID3D11Resource> resource;
         uavs[i]->GetResource(&resource);
         if (uav_desc.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D)
         {
            auto* const target = AcquireOutputTarget(device, context, gd, uav_desc.Format, output_size, {.unordered_access = true});
            if (!target)
               return false;
            outputs[i] = target->uav.Get();
            gd->output_twins.push_back({.engine = resource.Get(), .srv = target->srv.Get(), .luma = target->texture.Get(), .uav = target->uav.Get()});
         }
         else if (uav_desc.ViewDimension == D3D11_UAV_DIMENSION_BUFFER && uav_desc.Format == DXGI_FORMAT_UNKNOWN) // Structured: the sprite buckets
         {
            // The binning appends to the buckets that already have a twin this frame and fills the far layers' own, which the build
            // doesn't write. A bucket without a twin must never be left to the engine: its buffer holds the sprites of the last
            // frame the engine built natively, which its sprite draws would add again (a long gone object kept in the bokeh).
            const auto* const twin = (build_pass ? nullptr : gd->FindOutputTwinRecord(resource.Get()));
            if (twin && twin->uav)
            {
               outputs[i] = twin->uav.Get();
            }
            else
            {
               D3D11_BUFFER_DESC buffer_desc;
               static_cast<ID3D11Buffer*>(resource.Get())->GetDesc(&buffer_desc);
               const UINT elements = UINT(std::ceil(float(uav_desc.Buffer.NumElements) * float(output_size.x) * float(output_size.y) / (float(render_size.x) * float(render_size.y))));
               auto* const buffer = AcquireOutputBuffer(device, gd, elements, buffer_desc.StructureByteStride, uav_desc.Buffer.Flags);
               if (!buffer)
                  return false;
               gd->output_twins.push_back({.engine = resource.Get(), .srv = buffer->srv.Get(), .luma = buffer->buffer.Get(), .uav = buffer->uav.Get()});
               outputs[i] = buffer->uav.Get();
               initial_counts[i] = 0; // Every bucket starts the frame empty, as the engine's build leaves it
            }
         }
      }

      PatchPostHeader(rows, output_size);
      if (!UploadPostConstants(context, gd, rows))
         return false;
      Draw::D3D11::StateStack compute_state{.mask = Draw::COMPUTE};
      Draw::D3D11::Save(context, compute_state);
      ID3D11Buffer* const cb = gd->post_cb.Get();
      context->CSSetConstantBuffers(0, 1, &cb);
      ID3D11UnorderedAccessView* const no_uavs[uav_count] = {};
      context->CSSetUnorderedAccessViews(0, uav_count, no_uavs, nullptr); // UAVs first: an SRV still bound as UAV gets nulled
      context->CSSetShaderResources(0, srv_count, inputs);
      context->CSSetUnorderedAccessViews(0, uav_count, outputs, initial_counts);
      if (blur_pass && blur->columns)
      {
         context->Dispatch(output_size.x, (output_size.y + 127) / 128, 1);
      }
      else if (blur_pass)
      {
         context->Dispatch((output_size.x + 127) / 128, output_size.y, 1);
      }
      else if (build_pass)
      {
         const UINT group_pixels = (build->half ? 32 : 16);
         context->Dispatch((output_size.x + group_pixels - 1) / group_pixels, (output_size.y + group_pixels - 1) / group_pixels, 1);
      }
      else
      {
         original_draw(); // The binning strides over the buckets: its dispatch doesn't depend on the size
      }
      Draw::D3D11::Restore(context, compute_state);
      drawn = true;
   }
   else if (hash == DOF_SPRITE)
   {
      // The sprites (VS t3) of a bucket into a layer (out, out / 2, out / 4, or a slice of the far layers' array)
      ComPtr<ID3D11ShaderResourceView> sprites_srv;
      context->VSGetShaderResources(3, 1, &sprites_srv);
      ComPtr<ID3D11RenderTargetView> rtv;
      context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!sprites_srv || !rtv)
         return false;
      ComPtr<ID3D11Resource> sprites;
      sprites_srv->GetResource(&sprites);
      ID3D11ShaderResourceView* const sprites_twin = gd->FindOutputTwin(sprites.Get());
      if (!sprites_twin)
         return false;
      const uint2 size = ScaleSize(GetViewTextureSize(rtv.Get()), ratio);
      const ComPtr<ID3D11RenderTargetView> target = GetOutputTargetView(device, context, gd, rtv.Get(), size);
      if (!target)
         return false;
      Draw::D3D11::StateStack sprite_state{.mask = Draw::FULL_GRAPHICS};
      Draw::D3D11::Save(context, sprite_state);
      context->VSSetShaderResources(3, 1, &sprites_twin);
      ID3D11RenderTargetView* const target_view = target.Get();
      context->OMSetRenderTargets(1, &target_view, nullptr);
      SetViewportFullscreen(context, size);
      original_draw();
      Draw::D3D11::Restore(context, sprite_state);
      context->VSSetShaderResources(3, 1, sprites_srv.GetAddressOf()); // Not in FULL_GRAPHICS
      gd->dof_layers_open = true;
      drawn = true;
   }
   else if (hash == LAYER_RESAMPLE)
   {
      ComPtr<ID3D11RenderTargetView> rtv;
      context->OMGetRenderTargets(1, &rtv, nullptr);
      if (!rtv)
         return false;
      drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, ScaleSize(GetViewTextureSize(rtv.Get()), ratio));
   }
   else // The composite
   {
      ComPtr<ID3D11RenderTargetView> rtv;
      context->OMGetRenderTargets(1, &rtv, nullptr);
      gd->dof_layers_open = false;
      if (!rtv)
         return false;
      // A permutation without the blur reads the CoC first here: guided by its color (t0) too
      ComPtr<ID3D11ShaderResourceView> color_srv;
      context->PSGetShaderResources(0, 1, &color_srv);
      ComPtr<ID3D11ShaderResourceView> coc_srv;
      context->PSGetShaderResources(9, 1, &coc_srv);
      if (color_srv && coc_srv)
      {
         ComPtr<ID3D11Resource> color;
         color_srv->GetResource(&color);
         ID3D11ShaderResourceView* const color_twin = gd->FindOutputTwin(color.Get());
         if (!color_twin || !GetOutputSizedCoC(device, context, gd, coc_srv.Get(), color_srv.Get(), color_twin, output_size, ratio))
            return false;
      }
      drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, output_size, 6, [&](float (*cb)[4], [[maybe_unused]] const uint2* input_sizes) { PatchPostHeader(cb, output_size); });
      if (drawn)
      {
         DownscaleIntoEngineTarget(context, gd, rtv.Get());
         ++counters.dof_composites_upscaled;
      }
   }
   if (!drawn)
   {
      FallBackToRenderSize(device, context, gd, (blur_pass || build_pass || hash == DOF_SPRITE_BIN));
   }
   return drawn;
}

// The bloom pyramid at the output size, at the engine's first pyramid pass while upscaling. Luma's pyramid becomes the twin of
// the engine's target (the pass' t0): mip 0 copied from that target's twin, each next mip L blurred from mip L - 1 by the
// engine's shaders with the constants its native build has at these sizes (live at 0.5 and 1.0, 2026-10-05). For S the size of
// mip L - 1 and D of mip L: the columns into a temporary of (D.x, S.y), then the rows into mip L; c0.zw = the input's texel
// size, c1 = (S.x / D.x, S.y / D.y for the rows else 1, the pass' output size u32), c2 = (the input's mip u32, S u32). The
// variant is the one the engine picks for the axis' ratio. An axis that doesn't shrink gets no pass, the other one writes the
// mip (the engine leaves that last mip stale). The engine's own passes still run after it, at the render size.
bool BuildOutputSizedBloom(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd)
{
   ComPtr<ID3D11ShaderResourceView> scene_srv;
   context->CSGetShaderResources(0, 1, &scene_srv);
   if (!scene_srv || !EnsurePostConstants(device, gd))
      return false;
   for (const auto& shader : gd->bloom_shaders)
   {
      if (!shader)
         return false; // Not dispatched by the engine yet
   }
   ComPtr<ID3D11Resource> scene;
   scene_srv->GetResource(&scene);
   ID3D11ShaderResourceView* const scene_twin = gd->FindOutputTwin(scene.Get());
   if (!scene_twin)
      return false;
   ComPtr<ID3D11Resource> twin;
   scene_twin->GetResource(&twin);
   D3D11_TEXTURE2D_DESC twin_desc;
   static_cast<ID3D11Texture2D*>(twin.Get())->GetDesc(&twin_desc);
   const uint2 output_size = {twin_desc.Width, twin_desc.Height};

   D3D11_TEXTURE2D_DESC pyramid_desc = {};
   if (gd->bloom_pyramid)
   {
      gd->bloom_pyramid->GetDesc(&pyramid_desc);
   }
   if (pyramid_desc.Width != output_size.x || pyramid_desc.Height != output_size.y || pyramid_desc.Format != twin_desc.Format)
   {
      gd->ReleaseBloomPyramid();
      const CD3D11_TEXTURE2D_DESC desc(twin_desc.Format, output_size.x, output_size.y, 1, 0, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS); // Every mip
      bool created = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, &gd->bloom_pyramid)) &&
         SUCCEEDED(device->CreateShaderResourceView(gd->bloom_pyramid.Get(), nullptr, &gd->bloom_pyramid_srv));
      if (created)
      {
         gd->bloom_pyramid->GetDesc(&pyramid_desc);
      }
      for (UINT mip = 0; created && mip < pyramid_desc.MipLevels; mip++)
      {
         const CD3D11_SHADER_RESOURCE_VIEW_DESC srv_desc(D3D11_SRV_DIMENSION_TEXTURE2D, pyramid_desc.Format, mip, 1);
         const CD3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc(D3D11_UAV_DIMENSION_TEXTURE2D, pyramid_desc.Format, mip);
         created = SUCCEEDED(device->CreateShaderResourceView(gd->bloom_pyramid.Get(), &srv_desc, &gd->bloom_mip_srvs.emplace_back())) &&
            SUCCEEDED(device->CreateUnorderedAccessView(gd->bloom_pyramid.Get(), &uav_desc, &gd->bloom_mip_uavs.emplace_back()));
      }
      if (!created)
      {
         gd->ReleaseBloomPyramid();
         return false;
      }
   }
   context->CopySubresourceRegion(gd->bloom_pyramid.Get(), 0, 0, 0, 0, twin.Get(), 0, nullptr);

   // One pass of "bloom_shaders[shader]", "input" into "output" of "size", for the level from "source_size"
   const auto blur = [&](size_t shader, ID3D11ShaderResourceView* input, uint2 input_size, ID3D11UnorderedAccessView* output, uint2 size, uint2 source_size, float ratio_y) {
      // c2.x: mip 0 of the input, Luma's views are per mip
      const float rows[POST_MAX_ROWS][4] = {{0.f, 0.f, 1.f / float(input_size.x), 1.f / float(input_size.y)},
         {float(source_size.x) / float(size.x), ratio_y, std::bit_cast<float>(size.x), std::bit_cast<float>(size.y)},
         {0.f,
            std::bit_cast<float>(source_size.x),
            std::bit_cast<float>(source_size.y)}};
      if (!UploadPostConstants(context, gd, rows))
         return false;
      ID3D11UnorderedAccessView* const no_uav = nullptr;
      context->CSSetUnorderedAccessViews(0, 1, &no_uav, nullptr); // UAV first: an SRV still bound as UAV gets nulled
      context->CSSetShaderResources(0, 1, &input);
      context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
      context->CSSetShader(gd->bloom_shaders[shader].Get(), nullptr, 0);
      context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
      return true;
   };
   Draw::D3D11::StateStack compute_state{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(context, compute_state);
   ID3D11Buffer* const cb = gd->post_cb.Get();
   context->CSSetConstantBuffers(0, 1, &cb);
   bool built = true;
   for (UINT mip = 1; built && mip < pyramid_desc.MipLevels; mip++)
   {
      const uint2 source_size = MipSize(output_size, mip - 1);
      const uint2 size = MipSize(output_size, mip);
      const bool columns = size.x != source_size.x;
      const bool rows = size.y != source_size.y;
      ID3D11ShaderResourceView* input = gd->bloom_mip_srvs[mip - 1].Get();
      uint2 input_size = source_size;
      if (columns)
      {
         const uint2 columns_size = {size.x, source_size.y};
         ID3D11UnorderedAccessView* output = gd->bloom_mip_uavs[mip].Get();
         ID3D11ShaderResourceView* temporary_srv = nullptr;
         if (rows)
         {
            auto* const temporary = AcquireOutputTarget(device, context, gd, pyramid_desc.Format, columns_size, {.unordered_access = true, .clear = false});
            if (!temporary)
            {
               built = false;
               break;
            }
            output = temporary->uav.Get();
            temporary_srv = temporary->srv.Get();
         }
         const size_t shader = (mip == 1 ? 0 : (source_size.x == size.x * 2 ? 2 : 4));
         built = blur(shader, input, input_size, output, columns_size, source_size, 1.f);
         input = temporary_srv;
         input_size = columns_size;
      }
      if (built && rows)
      {
         const size_t shader = (mip == 1 ? 1 : (source_size.y == size.y * 2 ? 3 : 5));
         built = blur(shader, input, input_size, gd->bloom_mip_uavs[mip].Get(), size, source_size, float(source_size.y) / float(size.y));
      }
   }
   Draw::D3D11::Restore(context, compute_state);
   if (!built)
      return false;
   gd->output_twins.push_back({.engine = scene.Get(), .srv = gd->bloom_pyramid_srv.Get(), .luma = gd->bloom_pyramid.Get(), .engine_current = true});
   gd->bloom_scene = scene.Get();
   ++counters.bloom_pyramids_upscaled;
   return true;
}

// The bloom's 1x1 ("LAYER_RESAMPLE") and upsamples while upscaling, after "BuildOutputSizedBloom" (false: a pass reading
// another target). Each draws into the output pyramid's mip that is its engine target's counted from the last mip, from Luma's
// pyramid, the header patched (see "PatchPostHeader"). The upsample's weight c3.xyz is 1 / the upsample count (one per mip from
// the second last to mip 1; live 1 / 9 at 1080p, 1 / 10 at 4K), rescaled to the output's. Over twice the render size the output
// has a mip more: the upsample into the engine's mip 1 is then followed by the same draw into each extra mip, reading the
// previous result. The tonemap reads the last, the latest twin of the engine's target.
bool DrawOutputSizedBloomPass(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, bool upsample, const DrawFunction& original_draw)
{
   ComPtr<ID3D11ShaderResourceView> scene_srv;
   context->PSGetShaderResources(0, 1, &scene_srv);
   if (!scene_srv)
      return false;
   ComPtr<ID3D11Resource> scene;
   scene_srv->GetResource(&scene);
   if (scene.Get() != gd->bloom_scene.Get())
      return false;

   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr);
   D3D11_TEXTURE2D_DESC scene_desc;
   static_cast<ID3D11Texture2D*>(scene.Get())->GetDesc(&scene_desc);
   D3D11_TEXTURE2D_DESC pyramid_desc;
   gd->bloom_pyramid->GetDesc(&pyramid_desc);
   const uint2 scene_size = {scene_desc.Width, scene_desc.Height};
   const uint2 output_size = {pyramid_desc.Width, pyramid_desc.Height};
   UINT mip = 1;
   while (rtv && mip < scene_desc.MipLevels && !(MipSize(scene_size, mip) == GetViewTextureSize(rtv.Get())))
   {
      mip++;
   }
   if (!rtv || mip == scene_desc.MipLevels)
      return false; // Another pass reading the scene, into a target of no mip's size
   if (scene_desc.MipLevels < 3 || pyramid_desc.MipLevels < scene_desc.MipLevels)
   {
      FallBackToRenderSize(device, context, gd, false);
      return false;
   }
   const UINT extra_mips = pyramid_desc.MipLevels - scene_desc.MipLevels;
   const float weight_scale = float(scene_desc.MipLevels - 2) / float(pyramid_desc.MipLevels - 2);
   bool drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, MipSize(output_size, mip + extra_mips), upsample ? 5 : 4,
      [&](float (*cb)[4], [[maybe_unused]] const uint2* input_sizes) {
         PatchPostHeader(cb, output_size);
         if (upsample)
         {
            cb[3][0] *= weight_scale;
            cb[3][1] *= weight_scale;
            cb[3][2] *= weight_scale;
         }
      });
   if (drawn && upsample && mip == 1)
   {
      ComPtr<ID3D11Resource> engine_target;
      rtv->GetResource(&engine_target);
      ID3D11Buffer* const cb = gd->post_cb.Get(); // Still the patched constants
      for (UINT output_mip = extra_mips; drawn && output_mip >= 1; output_mip--)
      {
         ID3D11ShaderResourceView* const inputs[2] = {gd->bloom_pyramid_srv.Get(), gd->FindOutputTwin(engine_target.Get())};
         const uint2 size = MipSize(output_size, output_mip);
         const ComPtr<ID3D11RenderTargetView> target = GetOutputTargetView(device, context, gd, rtv.Get(), size);
         drawn = target != nullptr;
         if (!drawn)
            break;
         Draw::D3D11::StateStack upsample_state{.mask = Draw::FULL_GRAPHICS};
         Draw::D3D11::Save(context, upsample_state);
         context->PSSetConstantBuffers(0, 1, &cb);
         context->PSSetShaderResources(0, 2, inputs);
         ID3D11RenderTargetView* const target_view = target.Get();
         context->OMSetRenderTargets(1, &target_view, nullptr);
         SetViewportFullscreen(context, size);
         const D3D11_RECT scissor = {0, 0, LONG(size.x), LONG(size.y)};
         context->RSSetScissorRects(1, &scissor);
         original_draw();
         Draw::D3D11::Restore(context, upsample_state);
      }
      if (drawn)
      {
         ++counters.blooms_upscaled;
      }
   }
   if (!drawn)
   {
      FallBackToRenderSize(device, context, gd, false);
   }
   return drawn;
}

// A scanner overlay pass while upscaling (see "SCANNER"), into its render-sized target's twin at the output
// size (false: a target of another size). The meshes, the glow mask and the glow's add test the scene's depth-stencil
// there. The add ("LAYER_RESAMPLE") is routed here once the overlay ran ("scanner_open").
bool DrawOutputSizedScannerPass(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, const DrawFunction& original_draw)
{
   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr);
   const uint2 render_size = gd->render_size;
   if (!rtv || !(GetViewTextureSize(rtv.Get()) == render_size))
      return false;
   if (!DrawOutputSizedPostPass(device, context, gd, original_draw, gd->output_size))
   {
      FallBackToRenderSize(device, context, gd, false);
      return false;
   }
   gd->scanner_open = true;
   ++counters.scanner_passes_upscaled;
   return true;
}

// A blur of "POST_BLUR_PASSES" while upscaling, on an input Luma drew at the output size (false: another effect's, at the render
// size): into its render-sized target's twin, at the engine's px in output texels
bool DrawOutputSizedBlurPass(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, const PostBlurPass& blur, const DrawFunction& original_draw)
{
   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr);
   ComPtr<ID3D11ShaderResourceView> input_srv;
   context->PSGetShaderResources(0, 1, &input_srv);
   const uint2 render_size = gd->render_size;
   if (!rtv || !input_srv || !(GetViewTextureSize(rtv.Get()) == render_size))
      return false;
   ComPtr<ID3D11Resource> input;
   input_srv->GetResource(&input);
   if (!gd->FindOutputTwin(input.Get()))
      return false;
   const uint2 output_size = gd->output_size;
   const float texel_scale = (blur.columns ? float(render_size.x) / float(output_size.x) : float(render_size.y) / float(output_size.y));
   const UINT row_count = 1 + (UINT(std::bit_width(uint32_t(blur.offsets))) + 1) / 2;
   const bool drawn = DrawOutputSizedPostPass(device, context, gd, original_draw, output_size, row_count, [&](float (*cb)[4], [[maybe_unused]] const uint2* input_sizes) {
            cb[0][0] = 1.f / float(output_size.x);
            cb[0][1] = 1.f / float(output_size.y);
            for (UINT i = 0; i < 16; i++)
            {
               if ((blur.offsets & (1u << i)) != 0)
               {
                  cb[1 + i / 2][(i % 2) * 2] *= texel_scale;
               }
            } });
   if (!drawn)
   {
      FallBackToRenderSize(device, context, gd, false);
      return false;
   }
   ++counters.post_blurs_upscaled;
   return true;
}

// Any other draw before the tonemap into a target Luma drew at the output size this frame (a permutation no route lists): into the
// twin at its size, the engine's constants kept. Else it would land in the engine's target, which nothing reads anymore.
bool DrawIntoOutputTwin(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, const DrawFunction& original_draw)
{
   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr);
   if (!rtv)
      return false;
   ComPtr<ID3D11Resource> target;
   rtv->GetResource(&target);
   const auto* const twin = gd->FindOutputTwinRecord(target.Get());
   if (!twin || !twin->luma || twin->engine_current)
      return false;
   D3D11_TEXTURE2D_DESC twin_desc;
   static_cast<ID3D11Texture2D*>(twin->luma.Get())->GetDesc(&twin_desc);
   if (!DrawOutputSizedPostPass(device, context, gd, original_draw, {twin_desc.Width, twin_desc.Height}))
   {
      FallBackToRenderSize(device, context, gd, false);
      return false;
   }
   ++counters.twin_draws;
   return true;
}

// The tonemap while upscaling. Reading a target with a twin (u2 or the motion blur's), it draws from the twin into
// "upscaled_scene" at the output size; RT1, the FXAA luma, is left out (all targets must share a size, and FXAA doesn't
// run with TAA). Else (false, or the post fell back) it draws natively at the render size and is stretched at the first read.
bool DrawUpscaledTonemap(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, const DrawFunction& original_draw)
{
   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr);
   ComPtr<ID3D11ShaderResourceView> scene_srv;
   context->PSGetShaderResources(0, 1, &scene_srv);
   if (!rtv || !scene_srv)
      return false;
   rtv->GetResource(&gd->tonemap_target);
   ComPtr<ID3D11Resource> scene;
   scene_srv->GetResource(&scene);
   D3D11_RENDER_TARGET_VIEW_DESC rtv_desc;
   rtv->GetDesc(&rtv_desc);
   const uint2 size = gd->output_size;
   ID3D11ShaderResourceView* const upscaled_color = gd->FindOutputTwin(scene.Get());
   if (gd->post_fallback || !upscaled_color || !EnsureUpscaledScene(device, gd, size, rtv_desc.Format))
   {
      RestoreEngineInputs(device, context, gd, false); // The bloom
      return false;
   }
   const bool rcas = PrepareRCASInput(device, gd, size);
   Draw::D3D11::StateStack tonemap_state{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(context, tonemap_state);
   context->PSSetShaderResources(0, 1, &upscaled_color);
   // The other inputs with a twin too: the bloom (t2 or t3 by permutation) once it ran at the output size (see
   // "DrawOutputSizedBloomPass")
   constexpr UINT input_count = 6;
   ComPtr<ID3D11ShaderResourceView> srvs[input_count];
   context->PSGetShaderResources(0, input_count, srvs[0].GetAddressOf());
   for (UINT i = 1; i < input_count; i++)
   {
      if (!srvs[i])
         continue;
      ComPtr<ID3D11Resource> resource;
      srvs[i]->GetResource(&resource);
      if (ID3D11ShaderResourceView* const twin = gd->FindOutputTwin(resource.Get()))
      {
         context->PSSetShaderResources(i, 1, &twin);
      }
   }
   ID3D11RenderTargetView* const target = (rcas ? gd->tex_rcas_input_rtv.Get() : gd->upscaled_scene_rtv.Get());
   context->OMSetRenderTargets(1, &target, nullptr);
   SetViewportFullscreen(context, size);
   original_draw();
   Draw::D3D11::Restore(context, tonemap_state);
   if (rcas)
   {
      ++counters.rcas_draws;
      Effects::RCAS::D3D11::Draw(context, gd->tex_rcas_input_srv.Get(), gd->upscaled_scene_rtv.Get(), RCASSharpness);
   }
   gd->tonemap_upscaled = true;
   gd->upscaled_scene_filled = true;
   ++counters.tonemaps_upscaled;
   return true;
}

// A draw after the tonemap that reads or writes the engine's tonemap target uses "upscaled_scene" instead: the letterbox bars
// draw into it at the output size, the present reads it (stretched first when the tonemap drew natively at the render size)
bool RedirectTonemapTarget(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, const DrawFunction& original_draw)
{
   constexpr UINT read_slots = 8;
   ComPtr<ID3D11ShaderResourceView> srvs[read_slots];
   context->PSGetShaderResources(0, read_slots, srvs[0].GetAddressOf());
   int32_t read_slot = -1;
   for (UINT i = 0; i < read_slots; i++)
   {
      if (!srvs[i])
         continue;
      ComPtr<ID3D11Resource> resource;
      srvs[i]->GetResource(&resource);
      if (resource.Get() == gd->tonemap_target.Get())
      {
         read_slot = int32_t(i);
         break;
      }
   }
   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr);
   ComPtr<ID3D11Resource> written;
   if (rtv)
   {
      rtv->GetResource(&written);
   }
   // Drawn natively, the target stays the engine's until it's read
   const bool writes = gd->tonemap_upscaled && written.Get() == gd->tonemap_target.Get();
   if (read_slot < 0 && !writes)
      return false;

   const uint2 size = gd->output_size;
   if (read_slot >= 0 && !gd->upscaled_scene_filled)
   {
      D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc;
      srvs[read_slot]->GetDesc(&srv_desc);
      if (!EnsureUpscaledScene(device, gd, size, srv_desc.Format) ||
         !DrawScaled(context, gd->linear_clamp.Get(), srvs[read_slot].Get(), gd->upscaled_scene_rtv.Get()))
         return false;
      gd->upscaled_scene_filled = true;
      ++counters.tonemaps_stretched;
   }

   Draw::D3D11::StateStack redirect_state{.mask = Draw::FULL_GRAPHICS};
   Draw::D3D11::Save(context, redirect_state);
   if (read_slot >= 0)
   {
      ID3D11ShaderResourceView* const upscaled_scene = gd->upscaled_scene_srv.Get();
      context->PSSetShaderResources(UINT(read_slot), 1, &upscaled_scene);
   }
   if (writes)
   {
      // The draw's viewports and scissors, from the render size to the output size
      UINT viewports_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
      D3D11_VIEWPORT viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
      context->RSGetViewports(&viewports_count, viewports);
      UINT scissors_count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
      D3D11_RECT scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
      context->RSGetScissorRects(&scissors_count, scissors);
      const float scale_x = float(size.x) / float(gd->scene_size.x);
      const float scale_y = float(size.y) / float(gd->scene_size.y);
      for (UINT i = 0; i < viewports_count; i++)
      {
         viewports[i].TopLeftX *= scale_x;
         viewports[i].TopLeftY *= scale_y;
         viewports[i].Width *= scale_x;
         viewports[i].Height *= scale_y;
      }
      for (UINT i = 0; i < scissors_count; i++)
      {
         scissors[i] = {.left = LONG(scissors[i].left * scale_x), .top = LONG(scissors[i].top * scale_y), .right = LONG(std::ceil(scissors[i].right * scale_x)), .bottom = LONG(std::ceil(scissors[i].bottom * scale_y))};
      }
      context->RSSetViewports(viewports_count, viewports);
      context->RSSetScissorRects(scissors_count, scissors);
      ID3D11RenderTargetView* const target = gd->upscaled_scene_rtv.Get();
      context->OMSetRenderTargets(1, &target, nullptr);
   }
   ++counters.tonemap_redirects;
   original_draw();
   Draw::D3D11::Restore(context, redirect_state);
   return true;
}

// The native AO at the output size while upscaling. The engine scales its AO radius with the render size, but the horizon
// steps and the bilateral blur work in render pixels: below 100% every tap covers more of the world and the occlusion spreads
// (+4.3% at 50%). Luma runs the same shaders on output-sized copies of their inputs (HBAO and SSAO: half output-sized, then
// their upsample to the output size), with the constants they get at 100% (the render-size ones scaled by output/render),
// and scales the result down into the engine's AO target. The first pass decides for the frame; false = the pass runs
// natively. After it, a pass that can't run is skipped, never run natively: it would read inputs no pass wrote this frame
// (the engine's AO target keeps the last frame's instead).
bool RunOutputSizedAOPass(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, const OutputSizedAOPass& pass)
{
   const uint32_t frame = gd->frame;
   const bool first_pass = (pass.first_of != 0);
   if (first_pass)
   {
      if (!AOOutputSize || !gd->sr_active)
         return false;
   }
   else if (gd->ao.frame != frame)
   {
      return false;
   }
   else if (gd->ao.broken_frame == frame)
   {
      return true;
   }
   const auto fail = [&] {
      if (first_pass)
         return false;
      gd->ao.broken_frame = frame;
      ++counters.ao_output_size_aborts;
      return true;
   };
   if (!first_pass && (pass.modes & AOModeBit(gd->ao.mode)) == 0)
      return fail(); // A pass of another AO mode

   ID3D11DeviceContext1* const context1 = GetImmediateContext1(context, gd);
   auto* const ssao_vs = FindShader<ID3D11VertexShader>(device, "MEA_SSAO_VS"_h);
   if (!context1 || ssao_vs == nullptr || !DB::HasShader(device, "Scale_VS"_h) || !DB::HasShader(device, "Scale_PS"_h))
      return fail();
   ComPtr<ID3D11ShaderResourceView> srvs[3];
   if (pass.pixel)
   {
      context->PSGetShaderResources(0, 3, srvs[0].GetAddressOf());
   }
   else
   {
      context->CSGetShaderResources(0, 3, srvs[0].GetAddressOf());
   }

   const AOMode mode = (first_pass ? AOMode(std::countr_zero(pass.first_of)) : gd->ao.mode);
   const uint2 size = (first_pass ? gd->back_buffer_size : gd->ao.size);
   const bool half = (mode != AOMode::HBAOFull);
   const uint2 pass_size = (half ? uint2{size.x / 2, size.y / 2} : size);
   const uint2 layer_size = {(pass_size.x + 3) / 4, (pass_size.y + 3) / 4};
   uint2 render_size = gd->ao.render_size;
   if (first_pass)
   {
      // HBAO/SSAO: the engine's input is its half depth (a 2x2 min); the full linear depth it was made from replaces it.
      // SSAO's t0 is its 4x4 noise.
      const bool has_inputs = (mode == AOMode::HBAOFull ? (srvs[0] && srvs[1] && srvs[2]) : (gd->srv_scene_depth && gd->scene_depth_frame == frame && (mode != AOMode::SSAO || srvs[0])));
      if (!has_inputs)
         return false;
      render_size = GetViewTextureSize(mode == AOMode::HBAOFull ? srvs[0].Get() : gd->srv_scene_depth.Get());
      if (render_size.x == 0 || render_size.x >= size.x || render_size.y >= size.y)
         return false;
      if (gd->ao.size != size || gd->ao.mode != mode)
      {
         gd->ao = {};
         constexpr UINT rt_bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
         constexpr UINT uav_bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
         constexpr UINT rt_uav_bind = rt_bind | D3D11_BIND_UNORDERED_ACCESS;
         const CD3D11_BUFFER_DESC cb_desc(32 * 16, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
         // SSAO is single channel (R8 targets), HBAO carries a bent normal in .yzw
         const DXGI_FORMAT ao_format = (mode == AOMode::SSAO ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM);
         bool created = CreateTexture(device, DXGI_FORMAT_R32_FLOAT, size, rt_bind, &gd->ao.depth, &gd->ao.depth_srv, &gd->ao.depth_rtv) &&
            CreateTexture(device, ao_format, size, uav_bind, &gd->ao.result, &gd->ao.result_srv, nullptr, &gd->ao.result_uav) &&
            CreateTexture(device, ao_format, pass_size, rt_uav_bind, &gd->ao.blur, &gd->ao.blur_srv, &gd->ao.blur_rtv, &gd->ao.blur_uav) &&
            SUCCEEDED(device->CreateBuffer(&cb_desc, nullptr, &gd->ao.cb));
         if (mode != AOMode::SSAO)
         {
            created = created && CreateTexture(device, DXGI_FORMAT_R16_FLOAT, layer_size, uav_bind, &gd->ao.layer_depth, &gd->ao.layer_depth_srv, nullptr, &gd->ao.layer_depth_uav, 16) &&
               CreateTexture(device, DXGI_FORMAT_R8G8_SNORM, layer_size, uav_bind, &gd->ao.layer_normals, &gd->ao.layer_normals_srv, nullptr, &gd->ao.layer_normals_uav, 16);
         }
         if (half)
         {
            created = created && CreateTexture(device, DXGI_FORMAT_R32_FLOAT, pass_size, rt_bind, &gd->ao.half_depth, &gd->ao.half_depth_srv, &gd->ao.half_depth_rtv) &&
               CreateTexture(device, ao_format, pass_size, rt_uav_bind, &gd->ao.half_result, &gd->ao.half_result_srv, &gd->ao.half_result_rtv, &gd->ao.half_result_uav);
         }
         else
         {
            created = created && CreateTexture(device, DXGI_FORMAT_R10G10B10A2_UNORM, size, rt_bind, &gd->ao.normals, &gd->ao.normals_srv, &gd->ao.normals_rtv) &&
               CreateTexture(device, DXGI_FORMAT_R8_UNORM, size, rt_bind, &gd->ao.material, &gd->ao.material_srv, &gd->ao.material_rtv);
         }
         if (!created)
         {
            gd->ao = {};
            return false;
         }
         gd->ao.size = size;
         gd->ao.mode = mode;
      }
   }
   const float scale = float(size.x) / float(render_size.x);
   const uint32_t hash = (pass.runs_as != 0 ? pass.runs_as : pass.hash);

   constexpr UINT max_rows = 32;
   float rows[max_rows][4] = {};
   if (!ReadEngineConstants(context1, gd, pass.pixel, rows, pass.cb_rows))
      return fail();

   ID3D11ShaderResourceView* pass_srvs[3] = {srvs[0].Get(), srvs[1].Get(), srvs[2].Get()};
   ID3D11UnorderedAccessView* pass_uavs[2] = {};
   ID3D11RenderTargetView* pass_rtv = nullptr; // The pixel passes' target
   UINT groups[3] = {1, 1, 1};
   switch (hash)
   {
   case AO_DEINTERLEAVE:
   {
      // Point stretch: depth must not blend across edges, the material id indexes a normal basis table
      Draw::D3D11::StateStack stretch_state{.mask = Draw::FULL_GRAPHICS};
      Draw::D3D11::Save(context, stretch_state);
      ID3D11RenderTargetView* const targets[3] = {gd->ao.depth_rtv.Get(), gd->ao.normals_rtv.Get(), gd->ao.material_rtv.Get()};
      for (UINT i = 0; i < 3; i++)
      {
         DrawScaled(context, gd->point_clamp.Get(), srvs[i].Get(), targets[i]);
      }
      Draw::D3D11::Restore(context, stretch_state);
      rows[5][0] /= scale; // The depth scale, inversely proportional to the size
      pass_srvs[0] = gd->ao.depth_srv.Get();
      pass_srvs[1] = gd->ao.normals_srv.Get();
      pass_srvs[2] = gd->ao.material_srv.Get();
      pass_uavs[0] = gd->ao.layer_depth_uav.Get();
      pass_uavs[1] = gd->ao.layer_normals_uav.Get();
      // 16x16 threads per group, one 4x4 block of each layer (the engine adds a group)
      groups[0] = (size.x + 15) / 16 + 1;
      groups[1] = (size.y + 15) / 16 + 1;
      break;
   }
   case AO_HALF_DEINTERLEAVE:
   case SSAO:
   {
      // The full linear depth point stretched to the output size (the upsample's) and to half of it, where the engine's
      // 2x2 min would read the output-sized depth Luma doesn't have (identical at 50%, the render size is half the output)
      Draw::D3D11::StateStack stretch_state{.mask = Draw::FULL_GRAPHICS};
      Draw::D3D11::Save(context, stretch_state);
      DrawScaled(context, gd->point_clamp.Get(), gd->srv_scene_depth.Get(), gd->ao.depth_rtv.Get());
      // At a non integer ratio (67%) point taps land 1 or 2 render pixels apart: the normals HBAO rebuilds from neighbour
      // depths tilt (bent normal .zw +0.05 at 67%). Bilinear keeps the taps evenly spaced; 1:1 (50%) stays a plain copy.
      ID3D11SamplerState* const half_depth_sampler = render_size == pass_size ? gd->point_clamp.Get() : gd->linear_clamp.Get();
      DrawScaled(context, half_depth_sampler, gd->srv_scene_depth.Get(), gd->ao.half_depth_rtv.Get());
      Draw::D3D11::Restore(context, stretch_state);
      if (hash == SSAO)
      {
         // c2.xy = the size its depth loads scale UVs by (the kernel offsets are UV based). t0 = the noise. c0.xy (not read by
         // the PS) = the texel size Luma's VS tiles the noise by, one noise texel per pixel as at 100%.
         rows[0][0] = 1.f / float(pass_size.x);
         rows[0][1] = 1.f / float(pass_size.y);
         rows[2][0] = float(pass_size.x);
         rows[2][1] = float(pass_size.y);
         pass_srvs[1] = gd->ao.half_depth_srv.Get();
         pass_rtv = gd->ao.half_result_rtv.Get();
         break;
      }
      // c0.xy = the texel size (normals are rebuilt from depth), c5.x = the depth scale as Full's
      rows[0][0] = 1.f / float(pass_size.x);
      rows[0][1] = 1.f / float(pass_size.y);
      rows[5][0] /= scale;
      pass_srvs[0] = gd->ao.half_depth_srv.Get();
      pass_uavs[0] = gd->ao.layer_depth_uav.Get();
      pass_uavs[1] = gd->ao.layer_normals_uav.Get();
      // 16x16 threads per group, one 4x4 block of each layer (no extra group here)
      groups[0] = (pass_size.x + 15) / 16;
      groups[1] = (pass_size.y + 15) / 16;
      break;
   }
   case AO_HORIZON:
   case AO_HALF_HORIZON:
   {
      // The layer texel size, the deinterleave's depth scale back, the radius in pixels and its cap
      rows[1][0] = 1.f / float(layer_size.x);
      rows[1][1] = 1.f / float(layer_size.y);
      rows[1][2] = float(layer_size.x);
      rows[1][3] = float(layer_size.y);
      rows[2][0] *= scale;
      rows[2][1] *= scale;
      rows[2][2] *= scale;
      pass_srvs[0] = gd->ao.layer_depth_srv.Get();
      pass_srvs[1] = gd->ao.layer_normals_srv.Get();
      pass_uavs[0] = (half ? gd->ao.half_result_uav.Get() : gd->ao.result_uav.Get());
      groups[0] = (layer_size.x + 7) / 8;
      groups[1] = (layer_size.y + 7) / 8;
      groups[2] = 4; // 16 layers, 4 per group
      break;
   }
   case AO_BLUR_X:
   case AO_BLUR_Y:
   {
      // (W, H) as uints, then the texel size
      const UINT size_bits[2] = {pass_size.x, pass_size.y};
      std::memcpy(&rows[0][0], size_bits, sizeof(size_bits));
      rows[0][2] = 1.f / float(pass_size.x);
      rows[0][3] = 1.f / float(pass_size.y);
      const bool blur_x = (hash == AO_BLUR_X);
      ID3D11ShaderResourceView* const result_srv = (half ? gd->ao.half_result_srv.Get() : gd->ao.result_srv.Get());
      ID3D11UnorderedAccessView* const result_uav = (half ? gd->ao.half_result_uav.Get() : gd->ao.result_uav.Get());
      pass_srvs[0] = (half ? gd->ao.half_depth_srv.Get() : gd->ao.depth_srv.Get());
      pass_srvs[1] = (blur_x ? result_srv : gd->ao.blur_srv.Get());
      pass_uavs[0] = (blur_x ? gd->ao.blur_uav.Get() : result_uav);
      // 192 pixels along the blur, 2 lines across it, per group
      const uint2 blur_size = (blur_x ? pass_size : uint2{pass_size.y, pass_size.x});
      groups[0] = (blur_size.x + 191) / 192;
      groups[1] = (blur_size.y + 1) / 2;
      break;
   }
   case SSAO_BLUR_X:
   case SSAO_BLUR_Y:
   {
      // c0.xy = the texel size (the horizontal taps); the vertical ones are bilinear pair offsets in UV (c1.xz, c2.xz),
      // render texels apart
      rows[0][0] = 1.f / float(pass_size.x);
      rows[0][1] = 1.f / float(pass_size.y);
      const bool blur_x = (hash == SSAO_BLUR_X);
      if (!blur_x)
      {
         rows[1][0] /= scale;
         rows[1][2] /= scale;
         rows[2][0] /= scale;
         rows[2][2] /= scale;
      }
      pass_srvs[0] = (blur_x ? gd->ao.half_result_srv.Get() : gd->ao.blur_srv.Get());
      pass_rtv = (blur_x ? gd->ao.blur_rtv.Get() : gd->ao.half_result_rtv.Get());
      break;
   }
   case AO_UPSAMPLE:
   case SSAO_UPSAMPLE:
   {
      // c0 = (output W, H as uints, then the half texel size). A thread per half pixel writes the 2x2 output pixels at
      // (2 xy - 1, 2 xy): the engine's ceil(half / 16) groups leave the last column and row unwritten, one more group fills them
      const UINT size_bits[2] = {size.x, size.y};
      std::memcpy(&rows[0][0], size_bits, sizeof(size_bits));
      rows[0][2] = 1.f / float(pass_size.x);
      rows[0][3] = 1.f / float(pass_size.y);
      pass_srvs[0] = gd->ao.half_depth_srv.Get();
      pass_srvs[1] = gd->ao.depth_srv.Get();
      pass_srvs[2] = gd->ao.half_result_srv.Get();
      pass_uavs[0] = gd->ao.result_uav.Get();
      groups[0] = pass_size.x / 16 + 1;
      groups[1] = pass_size.y / 16 + 1;
      break;
   }
   default:
      return fail();
   }

   D3D11_MAPPED_SUBRESOURCE mapped;
   if (FAILED(context->Map(gd->ao.cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
      return fail();
   std::memcpy(mapped.pData, rows, sizeof(rows));
   context->Unmap(gd->ao.cb.Get(), 0);

   ComPtr<ID3D11UnorderedAccessView> engine_target_uav;
   const bool last_pass = (pass.last_of & AOModeBit(mode)) != 0;
   if (last_pass)
   {
      context->CSGetUnorderedAccessViews(0, 1, &engine_target_uav);
      if (!engine_target_uav)
         return fail();
   }

   ID3D11Buffer* const cb = gd->ao.cb.Get();
   if (pass.pixel)
   {
      // The engine's pixel shader and sampler, drawn with Luma's full screen VS (the engine's takes pixel positions from a
      // vertex buffer made for its size). The VS reads the texel size from the same constants.
      ComPtr<ID3D11PixelShader> engine_ps;
      context->PSGetShader(&engine_ps, nullptr, nullptr);
      Draw::D3D11::StateStack pixel_state{.mask = Draw::FULL_GRAPHICS};
      Draw::D3D11::Save(context, pixel_state);
      context->VSSetConstantBuffers(0, 1, &cb);
      context->PSSetConstantBuffers(0, 1, &cb);
      context->PSSetShaderResources(1, 1, &pass_srvs[1]);
      DrawPixelPass(context, nullptr, ssao_vs, engine_ps.Get(), pass_srvs[0],
         pass_rtv, pass_size);
      Draw::D3D11::Restore(context, pixel_state);
   }
   else
   {
      Draw::D3D11::StateStack compute_state{.mask = Draw::COMPUTE};
      Draw::D3D11::Save(context, compute_state);
      context->CSSetConstantBuffers(0, 1, &cb);
      context->CSSetShaderResources(0, 3, pass_srvs);
      context->CSSetUnorderedAccessViews(0, 2, pass_uavs, nullptr);
      context->Dispatch(groups[0], groups[1], groups[2]);
      Draw::D3D11::Restore(context, compute_state);
   }
   ++counters.ao_output_size_passes;
   if (first_pass)
   {
      gd->ao.render_size = render_size;
      gd->ao.frame = frame;
   }

   if (last_pass)
   {
      // Into the engine's AO target (RGBA8 for HBAO, R8 for SSAO), bilinear (a 2x2 average at 50%)
      ComPtr<ID3D11Resource> engine_target;
      engine_target_uav->GetResource(&engine_target);
      if (gd->ao.engine_target.Get() != engine_target.Get())
      {
         gd->ao.engine_target_rtv.Reset();
         gd->ao.engine_target = engine_target.Get();
         D3D11_UNORDERED_ACCESS_VIEW_DESC uav_desc;
         engine_target_uav->GetDesc(&uav_desc);
         const CD3D11_RENDER_TARGET_VIEW_DESC rtv_desc(D3D11_RTV_DIMENSION_TEXTURE2D, uav_desc.Format);
         if (FAILED(device->CreateRenderTargetView(engine_target.Get(), &rtv_desc, &gd->ao.engine_target_rtv)))
         {
            gd->ao.engine_target_rtv.Reset();
            gd->ao.engine_target.Reset(); // Retried next frame
            return fail();
         }
      }
      Draw::D3D11::StateStack downscale_state{.mask = Draw::FULL_GRAPHICS};
      Draw::D3D11::Save(context, downscale_state);
      DrawScaled(context, gd->linear_clamp.Get(), gd->ao.result_srv.Get(), gd->ao.engine_target_rtv.Get());
      Draw::D3D11::Restore(context, downscale_state);
   }
   return true;
}

// ---- Super resolution ----

// The upscaler's textures besides the resolve's. False on a failed creation. "recreated": the output lost the history.
bool PrepareSRTextures(ID3D11Device* device, GameDeviceData* gd, uint2 output_size, bool* recreated)
{
   *recreated = !gd->sr_output || gd->output_size != output_size;
   if (*recreated)
   {
      gd->sr_output_srv.Reset();
      gd->sr_output.Reset();
      if (!CreateTexture(device, DXGI_FORMAT_R16G16B16A16_FLOAT, output_size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, &gd->sr_output, &gd->sr_output_srv))
      {
         gd->sr_output.Reset();
         return false;
      }
      gd->output_size = output_size;
   }
   if (!gd->sr_exposure && !CreateTexture(device, DXGI_FORMAT_R32_FLOAT, {1, 1}, D3D11_BIND_SHADER_RESOURCE, &gd->sr_exposure, &gd->sr_exposure_srv))
   {
      gd->sr_exposure.Reset();
      return false;
   }
   return true;
}

// The device depth as r32f, in "sr_depth"
bool CopySceneDepth(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, uint2 size, ID3D11ShaderResourceView* depth)
{
   if (!gd->sr_depth || gd->sr_depth_size != size)
   {
      gd->ReleaseDepthCopy();
      if (!CreateTexture(device, DXGI_FORMAT_R32_FLOAT, size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd->sr_depth, &gd->sr_depth_srv, &gd->sr_depth_rtv))
      {
         gd->ReleaseDepthCopy();
         return false;
      }
      gd->sr_depth_size = size;
   }
   return Draw::D3D11::Copy(context, depth, gd->sr_depth_rtv.Get(), {.state_mask = Draw::FULL_GRAPHICS});
}

// This frame's camera, for a scene rendered at "size"
Camera MakeCamera(const GameDeviceData* gd, uint2 size)
{
   const float half_width = 0.5f * float(size.x), half_height = 0.5f * float(size.y);
   return {
      .jitter_pixels = {(JitterFlipX ? 1.f : -1.f) * gd->cam_jitter_clip_x * half_width, (JitterFlipY ? 1.f : -1.f) * gd->cam_jitter_clip_y * half_height},
      .mvs_scale = {(MVFlipX ? -1.f : 1.f) * MVScaleMult * half_width, (MVFlipY ? 1.f : -1.f) * MVScaleMult * half_height},
      // FSR reads the vertical FOV (DLSS ignores it) and asserts on <= 0: ~60 degrees if the captured m11 isn't positive
      .vert_fov = gd->cam_proj_m11 > 0.f ? 2.f * std::atan(1.f / gd->cam_proj_m11) : 1.047f,
      .near_plane = gd->cam_near,
      .far_plane = CAM_FAR,
   };
}

// ---- Frame generation ----

using Effects::MotionVectors::D3D11::Matrix44D;

// The per-view CB's view-projection without its jitter: that's a multiple of the w row added to the x and y rows, which are
// perpendicular to it without. False if it isn't a perspective with the frame's projection scale.
bool RemoveJitter(GameDeviceData::CameraView* view, float projection_m11)
{
   float* const m = view->view_projection;
   const float* const w = m + 12;
   const auto dot = [](const float* a, const float* b) { return double(a[0]) * b[0] + double(a[1]) * b[1] + double(a[2]) * b[2]; };
   const double w_length_squared = dot(w, w);
   if (!(std::abs(w_length_squared - 1.0) < 1e-2))
      return false;
   for (float* const row : {m, m + 4})
   {
      const double jitter = dot(row, w) / w_length_squared;
      for (size_t i = 0; i < 4; ++i)
         row[i] = float(row[i] - jitter * w[i]);
   }
   return std::abs(std::sqrt(dot(m + 4, m + 4)) / projection_m11 - 1.0) < 1e-2 && std::ranges::all_of(view->view_projection, [](float value) { return std::isfinite(value); }) && std::ranges::all_of(view->position, [](float value) { return std::isfinite(value); });
}

Matrix44D ToMatrix(const float (&rows)[16])
{
   Matrix44D matrix;
   std::ranges::copy(rows, matrix.m.begin());
   return matrix;
}

// Moves positions relative to "from" (the world's origin without) to relative to "to"
Matrix44D MakeTranslation(const float (*from)[3], const float (&to)[3])
{
   Matrix44D matrix;
   for (size_t i = 0; i < 3; ++i)
      matrix.m[i * 4 + 3] = (from ? double((*from)[i]) : 0.0) - double(to[i]);
   return matrix;
}

// The view, projection and reprojection the generators read, if the camera CB had them: without, Core makes them from the FOV and planes
void SetCameraMatrices(GameDeviceData* gd, Camera* camera)
{
   GameDeviceData::CameraView view = gd->cam_view;
   const GameDeviceData::CameraView previous = std::exchange(gd->fg_previous_view, {});
   if (view.frame != gd->frame || !RemoveJitter(&view, gd->cam_proj_m11))
      return;
   const Matrix44D view_projection = ToMatrix(view.view_projection);
   const auto absolute = MakeViewProjectionCamera((view_projection * MakeTranslation(nullptr, view.position)).m.data(), /*row_vectors*/ false, 1.0, /*inverted_depth*/ true);
   if (!absolute)
      return;
   camera->has_matrices = true;
   std::ranges::copy(absolute->world_to_view, camera->world_to_view);
   std::ranges::copy(absolute->view_to_clip, camera->view_to_clip);
   gd->fg_previous_view = view;
   ++counters.fg_cameras;
   if (previous.frame != gd->frame - 1)
      return; // Core resets the generator after a gap
   const Matrix44D reprojection = (ToMatrix(previous.view_projection) * MakeTranslation(&view.position, previous.position) * view_projection.GetInverted()).GetTransposed(); // For row vectors
   const Matrix44D inverse = reprojection.GetInverted();
   const auto finite = [](double value) { return std::isfinite(value); };
   if (!std::ranges::all_of(reprojection.m, finite) || !std::ranges::all_of(inverse.m, finite))
      return;
   const auto to_float = [](double value) { return float(value); };
   std::ranges::transform(reprojection.m, camera->clip_to_prev_clip, to_float);
   std::ranges::transform(inverse.m, camera->prev_clip_to_clip, to_float);
}

// The frame's depth, motion vectors and camera for the generators. Without them (menus, loading, videos) Core pauses.
// No "depth": "sr_depth" has it already.
bool PublishFrameGenerationInputs(const Call& call, GameDeviceData* gd, uint2 size, ID3D11ShaderResourceView* depth, ID3D11ShaderResourceView* mvs)
{
   ID3D11DeviceContext* const context = call.context;
   if (!gd->fg_mvs || gd->fg_mvs_size != size)
   {
      gd->fg_mvs_rtv.Reset();
      gd->fg_mvs_srv.Reset();
      gd->fg_mvs.Reset();
      if (!CreateTexture(call.device, DXGI_FORMAT_R16G16_FLOAT, size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd->fg_mvs, &gd->fg_mvs_srv, &gd->fg_mvs_rtv))
      {
         gd->fg_mvs.Reset();
         ++counters.fg_inputs_failures;
         return false;
      }
      gd->fg_mvs_size = size;
   }
   if ((depth && !CopySceneDepth(call.device, context, gd, size, depth)) || !Draw::D3D11::Copy(context, mvs, gd->fg_mvs_rtv.Get(), {.state_mask = Draw::FULL_GRAPHICS}))
   {
      ++counters.fg_inputs_failures;
      return false;
   }
   Camera camera = MakeCamera(gd, size);
   SetCameraMatrices(gd, &camera);
   call.device_data->SetRenderResolution(size, &camera);
   // After the resolution: a new one drops the tags
   DB::TagResource(context, DB::Scene::DEPTH, gd->sr_depth.Get());
   DB::TagResource(context, DB::Scene::MOTION_VECTORS, gd->fg_mvs.Get());
   gd->fg_inputs_frame = gd->frame;
   return true;
}

// The game's FXAA and no AA have no TAA resolve: the depth is the linear depth pass's input, the motion vectors the motion blur's (none
// with the game's Motion Blur off, no other pass is known to read them all)
void CaptureInputsWithoutResolve(const Call& call, GameDeviceData* gd, uint32_t hash)
{
   if (hash != LINEAR_DEPTH && hash != MB_TILE_COLUMNS_FROM_MV && hash != MB_VELOCITY)
      return;
   ComPtr<ID3D11ShaderResourceView> srv;
   call.context->PSGetShaderResources(0, 1, &srv);
   const uint2 size = GetViewTextureSize(srv.Get());
   if (size.x == 0 || size.y == 0)
      return;
   if (hash == LINEAR_DEPTH)
   {
      // A smaller view's doesn't replace the scene's, see "CaptureLinearDepth"
      if (gd->fg_depth_frame == gd->frame && size.x < gd->sr_depth_size.x)
         return;
      gd->fg_depth_frame = CopySceneDepth(call.device, call.context, gd, size, srv.Get()) ? gd->frame : UINT32_MAX;
      gd->scene_size = size; // For the camera of the next frame's scenes without a gbuffer pass
   }
   else if (gd->fg_depth_frame == gd->frame && gd->sr_depth_size == size && gd->cam_valid_this_frame && PublishFrameGenerationInputs(call, gd, size, nullptr, srv.Get()))
      ++counters.fg_inputs_motion_blur;
}

// The present into the game's back buffer, of a frame with inputs
bool WantsHudless(ID3D11DeviceContext* context, const GameDeviceData* gd)
{
   if (gd->fg_inputs_frame != gd->frame || gd->fg_hudless_frame == gd->frame || !gd->game_back_buffer)
      return false;
   ComPtr<ID3D11RenderTargetView> rtv;
   context->OMGetRenderTargets(1, &rtv, nullptr);
   ComPtr<ID3D11Resource> target;
   if (rtv)
      rtv->GetResource(&target);
   return target.Get() == gd->game_back_buffer;
}

// Runs the present a first time without its UI layer, into the generators' image without the UI: the same shader, constants, grain and
// dithering, so it differs by the UI only
void DrawHudless(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, const DrawFunction& original_draw)
{
   ComPtr<ID3D11RenderTargetView> rtv;
   ComPtr<ID3D11DepthStencilView> dsv;
   context->OMGetRenderTargets(1, &rtv, &dsv);
   const uint2 size = GetViewTextureSize(rtv.Get());
   D3D11_RENDER_TARGET_VIEW_DESC desc;
   rtv->GetDesc(&desc);
   if (!gd->fg_hudless || gd->fg_hudless_size != size || gd->fg_hudless_format != desc.Format)
   {
      gd->fg_hudless_rtv.Reset();
      gd->fg_hudless_srv.Reset();
      gd->fg_hudless.Reset();
      if (!CreateTexture(device, desc.Format, size, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, &gd->fg_hudless, &gd->fg_hudless_srv, &gd->fg_hudless_rtv))
      {
         gd->fg_hudless.Reset();
         return;
      }
      gd->fg_hudless_size = size;
      gd->fg_hudless_format = desc.Format;
   }
   ComPtr<ID3D11ShaderResourceView> ui;
   context->PSGetShaderResources(PRESENT_UI_SLOT, 1, &ui);
   ID3D11ShaderResourceView* const no_ui = nullptr; // Reads 0: transparent
   constexpr FLOAT BLACK[4] = {};
   context->ClearRenderTargetView(gd->fg_hudless_rtv.Get(), BLACK);
   context->OMSetRenderTargets(1, gd->fg_hudless_rtv.GetAddressOf(), nullptr);
   context->PSSetShaderResources(PRESENT_UI_SLOT, 1, &no_ui);
   original_draw();
   context->PSSetShaderResources(PRESENT_UI_SLOT, 1, ui.GetAddressOf());
   context->OMSetRenderTargets(1, rtv.GetAddressOf(), dsv.Get());
   DB::TagResource(context, DB::Fg::HUDLESS, gd->fg_hudless.Get());
   gd->fg_hudless_frame = gd->frame;
   ++counters.fg_hudless;
}

// ---- The TAA resolve ----

// The hooked TAA resolve dispatch replaced with SR (or, for the DOF variant, run first and then overwritten by it)
DrawResult ReplaceTAAResolve(const Call& call, GameDeviceData* gd, bool dof_variant, const DrawFunction& original_dispatch)
{
   ID3D11Device* const device = call.device;
   ID3D11DeviceContext* const context = call.context;
   if (!gd->sr_active && !gd->fg_active)
      return DrawResult::None;
   if (gd->sr_active)
      gd->taa_resolve_frame = gd->frame;
   gd->fg_resolve_frame = gd->frame;
   // The frame the resolve comes back (after the galaxy map), still at the game's own scale: the native TAA resolves it,
   // so the upscaler isn't created for that size one frame before the render scale reallocates everything again
   const bool upscale = gd->sr_active && (!game_render_settings || game_render_settings_written);
   if (!upscale && !gd->fg_active)
      return DrawResult::None;

   // The resolve's bindings first: its input size keys the camera probe and the SR settings
   ComPtr<ID3D11ShaderResourceView> srv_depth, srv_mvs, srv_color;
   context->CSGetShaderResources(0, 1, &srv_depth); // t0
   context->CSGetShaderResources(1, 1, &srv_mvs); // t1
   context->CSGetShaderResources(3, 1, &srv_color); // t3
   ComPtr<ID3D11UnorderedAccessView> uav_resolved, uav_history;
   context->CSGetUnorderedAccessViews(2, 1, &uav_resolved); // u2
   context->CSGetUnorderedAccessViews(3, 1, &uav_history); // u3
   if (!srv_depth || !srv_mvs || !srv_color || !uav_resolved)
      return DrawResult::None;

   ComPtr<ID3D11Resource> res_depth, res_mvs, res_color, res_u2;
   srv_depth->GetResource(&res_depth);
   srv_mvs->GetResource(&res_mvs);
   srv_color->GetResource(&res_color);
   uav_resolved->GetResource(&res_u2);

   // The render res comes from the t3 scene-color texture: the engine renders the whole frame up to the tonemap at its
   // render scale (separate, smaller targets), which also keys the camera CB. The upscaler outputs at the swapchain size
   // when the engine renders below it, else at the render size (DLAA).
   const uint2 size = GetViewTextureSize(srv_color.Get());
   if (size.x == 0 || size.y == 0)
      return DrawResult::None;
   gd->scene_size = size;
   const uint2 output_size = size.x <= gd->back_buffer_size.x && size.y <= gd->back_buffer_size.y ? gd->back_buffer_size : size;

   // The camera is normally captured at a scene VS this frame (see "CaptureCamera"); the bound-CB probe is the fallback
   if (ID3D11DeviceContext1* const context1 = gd->cam_valid_this_frame ? nullptr : GetImmediateContext1(context, gd))
   {
      // Guarded: it reads the map cache, which Frostbite worker threads mutate via OnMap
      const std::shared_lock lock(gd->map_cache.mutex);
      if (!gd->cam_probe_slot || !TryStoreCamera(context1, gd, gd->cam_probe_slot->compute, gd->cam_probe_slot->slot, &size))
      {
         // Slots 2/1/3 first (the observed camera slots), then the whole CB range: frames without a main
         // gbuffer pass (menus) bind the per-view CB at less common slots, if at all. TryStoreCamera's
         // validation (layout signature + render-res match) rejects non-camera CBs, so the wide scan is safe.
         constexpr UINT PROBE_SLOTS[] = {2, 1, 3, 0, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13};
         for (const UINT slot : PROBE_SLOTS)
         {
            const bool vertex = TryStoreCamera(context1, gd, false, slot, &size);
            if (vertex || TryStoreCamera(context1, gd, true, slot, &size))
            {
               gd->cam_probe_slot = GameDeviceData::CameraSlot{.compute = !vertex, .slot = slot};
               break;
            }
         }
      }
      if (gd->cam_valid_this_frame)
         ++counters.camera_probe;
   }
   // No camera (menu and dialogue frames without a main gbuffer pass), no jitter: SR with jitter 0 on the jittered scene
   // shakes every frame. The native resolve de-jitters itself.
   // Must stay before the DOF variant's dispatch below, so None still means the native dispatch runs exactly once.
   if (!gd->cam_valid_this_frame)
   {
      ++counters.camera_misses;
      return DrawResult::None;
   }
   // For frame generation also with the native resolve, which leaves these inputs as they are
   const bool published = gd->fg_active && PublishFrameGenerationInputs(call, gd, size, srv_depth.Get(), srv_mvs.Get());
   if (published)
      ++counters.fg_inputs_resolve;
   if (!upscale)
      return DrawResult::None;
   // Never an upscaler with its own auto exposure
   if (scene_exposure <= 0.f)
   {
      ++counters.exposure_misses;
      return DrawResult::None;
   }

   // The hand-off into u2/u3 is the copy CS (see Luma_MEA_CopyColor.hlsl): the game's "Buffer Format" setting swaps them
   // between rgba16f and r11g11b10_float, where a plain copy silently no-ops, and u3 needs the native history encoding.
   // Upscaling, it downsamples: u2 feeds the render-sized passes up to the tonemap, u3 the native fallback.
   // Without it (shaders still compiling, or u2 of another size) the native resolve runs. Checked every dispatch: the
   // transient pool can recycle a pointer for a texture of another format, so a pointer key would go stale.
   auto* const copy_cs = FindShader<ID3D11ComputeShader>(device, "MEA_CopyColor"_h);
   auto* const history_cs = FindShader<ID3D11ComputeShader>(device, "MEA_CopyColorHistory"_h);
   const auto provider = SR::GetActiveType(device);
   const bool copy_depth = provider == SR::Type::Fsr3;
   D3D11_TEXTURE2D_DESC u2_desc = {};
   if (ComPtr<ID3D11Texture2D> u2; SUCCEEDED(res_u2.As(&u2)))
      u2->GetDesc(&u2_desc);
   if (u2_desc.Format == DXGI_FORMAT_R11G11B10_FLOAT)
      ++counters.u2_r11g11b10;
   if (!copy_cs || !history_cs || uint2{u2_desc.Width, u2_desc.Height} != size || (copy_depth && !(DB::HasShader(device, "Copy_VS"_h) && DB::HasShader(device, "Copy_PS"_h))))
   {
      ++counters.handoff_incompatible;
      return DrawResult::None;
   }

   // DOF variant (see "TAA_RESOLVE_DOF"): the native dispatch is issued here first; from then on every exit
   // must return Replaced, never None: the fall-through dispatch would run the resolve twice.
   if (dof_variant)
   {
      // It writes u0 (mask) and u4/u5 (the temporally filtered CoC); its u2/u3 color is overwritten by the SR copy below,
      // and the SR inputs (t0/t1/t3) stay bound and unchanged across it
      original_dispatch();
      ++counters.dof_resolves;
   }
   // Back to the native TAA: for this frame (the upscaler's shaders may still be compiling), then until the upscaler is picked again
   const auto suppress_sr = [&] {
      ++counters.sr_failures;
      gd->sr_active = false;
      if (++gd->sr_failed_frames < MAX_SR_FAILED_FRAMES)
         return dof_variant ? DrawResult::Replaced : DrawResult::None;
      gd->failed_provider = provider;
      Log::Warning("MEA: super resolution failed at {}x{} to {}x{}, the game's TAA runs until another upscaler is picked", size.x, size.y, output_size.x, output_size.y);
      return dof_variant ? DrawResult::Replaced : DrawResult::None;
   };

   bool recreated = false;
   if (!PrepareSRTextures(device, gd, output_size, &recreated) || (copy_depth && !published && !CopySceneDepth(device, context, gd, size, srv_depth.Get())))
      return suppress_sr();
   context->UpdateSubresource(gd->sr_exposure.Get(), 0, nullptr, &scene_exposure, sizeof(scene_exposure), sizeof(scene_exposure));

   // Frame generation published the camera, with more, and copies of the depth and motion vectors
   if (!published)
   {
      const Camera camera = MakeCamera(gd, size);
      call.device_data->SetRenderResolution(size, &camera);
      DB::TagResource(context, DB::Scene::DEPTH, copy_depth ? gd->sr_depth.Get() : res_depth.Get());
      DB::TagResource(context, DB::Scene::MOTION_VECTORS, res_mvs.Get());
   }
   gd->render_size = size;
   // After the resolution: a new one drops the tags. No reactive mask: MEA has no usable reactivity source
   DB::TagResource(context, DB::Sr::COLOR, res_color.Get());
   DB::TagResource(context, DB::Sr::OUTPUT, gd->sr_output.Get());
   DB::TagResource(context, DB::Sr::EXPOSURE, gd->sr_exposure.Get());
   // Smooth FOV changes are left to the upscaler's own history rejection: resetting every ramp frame starves it
   if (!SR::Draw(context, {.output_size = output_size, .render_size = size, .reset = gd->reset_sr || recreated}))
      return suppress_sr();

   Draw::D3D11::StateStack compute_state{.mask = Draw::COMPUTE};
   Draw::D3D11::Save(context, compute_state);
   // UAVs first, then the SRV (an SRV whose resource is still UAV-bound gets silently nulled)
   ID3D11UnorderedAccessView* const uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {uav_resolved.Get()};
   context->CSSetUnorderedAccessViews(0, UINT(std::size(uavs)), uavs, nullptr);
   context->CSSetShaderResources(0, 1, gd->sr_output_srv.GetAddressOf());
   context->CSSetSamplers(0, 1, gd->linear_clamp.GetAddressOf()); // A downsample when upscaling
   context->CSSetShader(copy_cs, nullptr, 0);
   context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   if (uav_history)
   {
      context->CSSetShader(history_cs, nullptr, 0); // The native history encoding, see the shader
      context->CSSetUnorderedAccessViews(0, 1, uav_history.GetAddressOf(), nullptr);
      context->Dispatch((size.x + 7) / 8, (size.y + 7) / 8, 1);
   }
   Draw::D3D11::Restore(context, compute_state);
   ++counters.handoff_cs;
   ++counters.sr_draws;
   if (output_size != size)
      gd->output_twins.push_back({.engine = res_u2, .srv = gd->sr_output_srv});
   gd->sr_drawn = true;
   gd->sr_failed_frames = 0;
   return DrawResult::Replaced;
}

// ---- Events ----

// The depth of field's passes while upscaling, once its input has a twin (the motion blur's or u2)
bool IsDoFPass(const GameDeviceData& gd, uint32_t hash, bool compute)
{
   if (compute)
      return hash == DOF_SPRITE_BIN || std::ranges::find(DOF_BLUR_PASSES, hash, &DoFBlurPass::hash) != std::end(DOF_BLUR_PASSES) ||
         std::ranges::find(DOF_SPRITE_BUILD_PASSES, hash, &DoFSpriteBuildPass::hash) != std::end(DOF_SPRITE_BUILD_PASSES);
   return hash == DOF_SPRITE || Contains(DOF_COMPOSITE, hash) || (hash == LAYER_RESAMPLE && gd.dof_layers_open);
}

// A pixel draw between the upscaler and the tonemap, at the output size. False if no route takes it.
bool DrawAtOutputSize(ID3D11Device* device, ID3D11DeviceContext* context, GameDeviceData* gd, uint32_t hash, const DrawFunction& original_draw)
{
   const bool layer_resample = hash == LAYER_RESAMPLE && !gd->dof_layers_open;
   if (!gd->post_fallback && Contains(MOTION_BLUR, hash) && DrawOutputSizedMotionBlurPass(device, context, gd, hash, original_draw))
      return true;
   if (!gd->post_fallback && gd->bloom_scene && (hash == BLOOM_UPSAMPLE || layer_resample) && DrawOutputSizedBloomPass(device, context, gd, hash == BLOOM_UPSAMPLE, original_draw))
      return true;
   if (!gd->post_fallback && (Contains(SCANNER, hash) || (layer_resample && gd->scanner_open)) && DrawOutputSizedScannerPass(device, context, gd, original_draw))
      return true;
   const auto* const blur = std::ranges::find(POST_BLUR_PASSES, hash, &PostBlurPass::hash);
   if (!gd->post_fallback && blur != std::end(POST_BLUR_PASSES) && DrawOutputSizedBlurPass(device, context, gd, *blur, original_draw))
      return true;
   return !gd->post_fallback && DrawIntoOutputTwin(device, context, gd, original_draw);
}

DrawResult RouteDraw(const Call& call)
{
   ID3D11Device* const device = call.device;
   ID3D11DeviceContext* const context = call.context;
   GameDeviceData* const gd = call.device_data->game;
   const bool compute = call.dispatch != nullptr;
   const uint32_t hash = call.hashes[size_t(compute ? ShaderStage::Compute : ShaderStage::Pixel)];
   // Also runs on Frostbite's deferred contexts (worker threads)
   const bool immediate = context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE;

   if (!compute && hash == VIDEO_DECODE)
      video_decoded.store(true, std::memory_order_relaxed);
   const bool dof_resolve = compute && Contains(TAA_RESOLVE_DOF, hash);
   const bool resolve = dof_resolve || (compute && Contains(TAA_RESOLVE, hash));
   if (!immediate)
   {
      if (resolve)
      {
         call.device_data->MarkPass(PassMarker::Taa);
         deferred_taa_resolves.fetch_add(1, std::memory_order_relaxed); // SR can't run on a deferred context: native TAA
      }
      return DrawResult::None;
   }
   // The loading present sees it in the same frame
   if (cb_luma_global_settings.GameSettings.VideoActive == 0.f && video_decoded.load(std::memory_order_relaxed))
   {
      cb_luma_global_settings.GameSettings.VideoActive = 1.f;
      Resources::LumaCBuffers::MarkSettingsDirty();
   }

   if (!compute && !gd->cam_valid_this_frame)
      CaptureCamera(context, gd, call.hashes[size_t(ShaderStage::Vertex)]);

   // Luma's own passes may have run before the game's draw: a variant's requests are bound here, not after the event
   DrawFunction original_draw = [&call] {
      if (call.variant_stages.Any())
         Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
      Draw::RunOriginal(call);
   };
   const bool tonemap = !compute && IsTonemap(hash);
   bool wrapped_draw = false; // "original_draw" does more than the game's draw
   if (tonemap)
   {
      call.device_data->MarkPass(PassMarker::MainPostProcessing);
      CaptureExposure(context, gd);
      // Every path below that draws the tonemap draws it with the effect sliders
      wrapped_draw = WrapTonemapEffects(device, context, gd, &original_draw);
   }
   if (gd->fg_active && !compute && call.hashes[size_t(ShaderStage::Vertex)] == PRESENT_VS && WantsHudless(context, gd))
   {
      // Whichever scene the paths below draw the present with
      original_draw = [device, context, gd, present = std::move(original_draw)] {
         DrawHudless(device, context, gd, present);
         present();
      };
      wrapped_draw = true;
   }

   // For SMAA only while it runs: it ran last frame (the first FXAA frame goes without predication)
   if (!compute && hash == LINEAR_DEPTH && ((SMAAEnable && SMAAPredication && gd->frame - gd->smaa_frame <= 1) || (AOOutputSize && gd->sr_active)))
      CaptureLinearDepth(device, context, gd);
   // Two frames in a row without a resolve: these passes come before it
   if (gd->fg_active && !compute && gd->fg_inputs_frame != gd->frame && gd->frame - gd->fg_resolve_frame > 1)
      CaptureInputsWithoutResolve(call, gd, hash);
   if (!compute && hash == FXAA)
   {
      ++counters.fxaa_draws;
      if (SMAAEnable && DB::HasShader(device, "SMAA_Edge_PS"_h))
         return ReplaceFXAAWithSMAA(call, gd);
   }

   const auto* const ao_pass = std::ranges::find_if(OUTPUT_SIZED_AO_PASSES, [&](const OutputSizedAOPass& pass) { return pass.hash == hash && pass.pixel != compute; });
   if (ao_pass != std::end(OUTPUT_SIZED_AO_PASSES) && RunOutputSizedAOPass(device, context, gd, *ao_pass))
      return DrawResult::Replaced;

   // The bloom pyramid's shaders, kept for "BuildOutputSizedBloom", which runs at the first one while upscaling (then the engine's)
   if (const auto* const bloom = std::ranges::find(BLOOM_PYRAMID, hash); compute && bloom != std::end(BLOOM_PYRAMID))
   {
      auto& shader = gd->bloom_shaders[bloom - std::begin(BLOOM_PYRAMID)];
      if (!shader)
         context->CSGetShader(&shader, nullptr, nullptr);
      if (bloom == std::begin(BLOOM_PYRAMID) && !gd->output_twins.empty() && !gd->post_fallback && !BuildOutputSizedBloom(device, context, gd))
         FallBackToRenderSize(device, context, gd, true); // No output-sized tonemap over a render-sized bloom
   }

   if (!gd->output_twins.empty())
   {
      if (!gd->post_fallback && IsDoFPass(*gd, hash, compute))
      {
         if (DrawOutputSizedDoFPass(device, context, gd, hash, original_draw))
            return DrawResult::Replaced;
         if (!gd->post_fallback)
            FallBackToRenderSize(device, context, gd, compute);
      }
      // After a fallback the engine's buckets still hold the sprites of the last frame it built natively (this frame's are in their
      // twins, whose counts its draws copy): the binning and the sprites are skipped, the frame goes without bokeh
      if (gd->post_fallback && hash == (compute ? DOF_SPRITE_BIN : DOF_SPRITE))
      {
         ComPtr<ID3D11ShaderResourceView> bucket_srv;
         if (compute)
            context->CSGetShaderResources(3, 1, &bucket_srv);
         else
            context->VSGetShaderResources(3, 1, &bucket_srv);
         ComPtr<ID3D11Resource> bucket;
         if (bucket_srv)
            bucket_srv->GetResource(&bucket);
         if (bucket && gd->FindOutputTwinRecord(bucket.Get()))
            return DrawResult::Replaced;
      }
      // A native dispatch between the upscaler and the tonemap reads current engine textures (as the draws below)
      if (compute)
      {
         if (!gd->tonemap_target)
            RestoreEngineInputs(device, context, gd, true);
      }
      else if (hash != 0)
      {
         // The tonemap at the output size, then every draw on its target (see "upscaled_scene")
         if (gd->tonemap_target)
         {
            if (RedirectTonemapTarget(device, context, gd, original_draw))
               return DrawResult::Replaced;
         }
         else if (tonemap ? DrawUpscaledTonemap(device, context, gd, original_draw) : DrawAtOutputSize(device, context, gd, hash, original_draw))
            return DrawResult::Replaced;
         else if (!tonemap)
            RestoreEngineInputs(device, context, gd, false); // It draws natively at the render size: what it reads must be current there
      }
   }

   if (tonemap && RCASSharpness > 0.f && gd->sr_drawn)
   {
      if (DrawTonemapWithRCAS(call, gd, original_draw) != DrawResult::None)
         return DrawResult::Replaced;
   }
   if (wrapped_draw)
   {
      original_draw();
      return DrawResult::Replaced;
   }
   if (!resolve)
      return DrawResult::None;
   call.device_data->MarkPass(PassMarker::Taa);
   gd->taa_detected = true;
   ++counters.taa_resolves;
   return ReplaceTAAResolve(call, gd, dof_resolve, original_draw);
}

DrawResult OnVariantDraw(const Call& call)
{
   const DrawResult result = RouteDraw(call);
   // Core doesn't bind them after an event that ran Luma's passes
   if (result == DrawResult::None)
      Shaders::Variants::D3D11::BindRequestedResources(call.context, call.variant_stages);
   return result;
}

DrawResult OnDrawOrDispatch(const Call& call)
{
   return call.variant_stages.Any() ? DrawResult::None : RouteDraw(call);
}

void OnInitDevice(DeviceData& data)
{
   auto* const device = std::get<ID3D11Device*>(data.device);
   CD3D11_SAMPLER_DESC desc(D3D11_DEFAULT); // Linear, clamp
   device->CreateSamplerState(&desc, &data.game->linear_clamp);
   desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
   device->CreateSamplerState(&desc, &data.game->point_clamp);
   // Before the game sets its HDR mode, which it does after its swapchain
   static std::once_flag once;
   std::call_once(once, NvapiHdr::Install);
}

// The buffer the game draws its present into
void FindGameBackBuffer(GameDeviceData* gd, IDXGISwapChain* swapchain)
{
   ComPtr<ID3D11Resource> buffer;
   if (const auto game_buffer = Display::Swapchain::DXGI::GetGameBuffer(swapchain))
      game_buffer.As(&buffer);
   gd->game_back_buffer = buffer.Get();
}

void OnInitSwapchain(DeviceData& data, IDXGISwapChain* swapchain, bool)
{
   data.game->back_buffer_size = data.GetResolutions().output;
   data.game->applied_hdr = -1;
   FindGameBackBuffer(data.game, swapchain);
}

// The game's HDR request as DXGI's: its PQ back buffer, that Core presents as HDR10 (turning Windows HDR on), else its SDR one
void UpdateGameHdr(GameDeviceData* gd, IDXGISwapChain* swapchain)
{
   const int32_t hdr = NvapiHdr::requested_hdr.load();
   const int32_t space = hdr == 1 ? 3 : 0; // PQ, gamma
   constexpr auto SPACE = Display::Keys::COMPOSITION_POST_PROCESS_SPACE;
   if (hdr >= 0 && gd->applied_hdr != hdr)
   {
      const bool set = Display::Swapchain::DXGI::SetColorSpace(swapchain, hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
      Display::DisplayMode::SetGameHdr(hdr == 1);
      Settings::SetDefault(SPACE, space);
      gd->applied_hdr = hdr;
      Log::Info("MEA HDR: the swapchain is {} ({})", hdr ? "HDR10" : "SDR", set ? "set" : "not set");
   }
   // Composition reads it at this present
   const uint32_t wanted = uint32_t(Settings::Find(SPACE.key) ? Settings::Get(SPACE) : space);
   if (auto& composed = cb_luma_global_settings.DisplayComposition.PostProcessSpaceType; composed != wanted)
   {
      composed = wanted;
      Resources::LumaCBuffers::MarkSettingsDirty();
   }
}

void OnPresent(DeviceData& data, IDXGISwapChain* swapchain)
{
   GameDeviceData* const gd = data.game;
   auto* const device = std::get<ID3D11Device*>(data.device);
   gd->back_buffer_size = data.GetResolutions().output;
   UpdateGameHdr(gd, swapchain);
   FindGameBackBuffer(gd, swapchain);

   const bool enabled = Settings::IsEnabled();
   const auto provider = SR::GetActiveType(device);
   if (provider != gd->last_provider)
      gd->sr_failed_frames = 0;
   gd->last_provider = provider;
   if (provider != gd->failed_provider)
      gd->failed_provider = SR::Type::None;
   gd->sr_active = enabled && SR::IsActive() && provider != SR::Type::None && gd->failed_provider == SR::Type::None;
   gd->fg_active = enabled && FG::ShouldGenerate();
   if (!gd->fg_active && gd->fg_mvs)
      gd->ReleaseFrameGeneration();
   // The upscaler's history restarts after any frame it didn't draw (menus, loading, FXAA mode, just picked)
   gd->reset_sr = !std::exchange(gd->sr_drawn, false);
   gd->scene = data.HasPass(PassMarker::MainPostProcessing);
   UpdateWorldRenderSettings(device, enabled, gd->sr_active);
   // The render scale only while there's a TAA resolve to upscale at: without one (the galaxy map) the engine would only
   // stretch the frame. A few frames of grace, so a frame without the resolve doesn't reallocate the targets twice.
   constexpr uint32_t RENDER_SCALE_GRACE_FRAMES = 30;
   UpdateGameRenderSettings(enabled, gd->sr_active && gd->taa_resolve_frame != UINT32_MAX && gd->frame - gd->taa_resolve_frame <= RENDER_SCALE_GRACE_FRAMES);
#if DEVELOPMENT
   // The permutation census knobs, written after Luma's own writes so they win (the resample mode included). One byte: every
   // value fits and the enums' upper bytes are 0.
   const auto apply_engine_mode = [](uint8_t* settings, size_t offset, int32_t forced, uint32_t* value) {
      if (!settings)
         return;
      if (forced >= 0)
         settings[offset] = uint8_t(forced);
      *value = settings[offset];
   };
   apply_engine_mode(world_render_settings, WORLD_RENDER_POST_PROCESS_ANTIALIASING_MODE, DevEngineAaMode, &DevEngineAaModeValue);
   apply_engine_mode(game_render_settings, RENDER_SCALE_RESAMPLE_MODE, DevEngineResampleMode, &DevEngineResampleModeValue);
#endif
   gd->output_twins.clear();
   if (!gd->sr_active)
   {
      if (gd->sr_output)
      {
         gd->sr_output_srv.Reset();
         gd->sr_output.Reset();
         gd->ReleaseUpscaledScene();
         gd->ao = {};
      }
      if (!gd->fg_active)
         gd->ReleaseDepthCopy();
      gd->render_size = gd->back_buffer_size;
      // Core reads frame generation's inputs after this, and another resolution would drop them
      if (gd->fg_inputs_frame != gd->frame)
         data.SetRenderResolution(gd->back_buffer_size);
   }
   for (auto& target : gd->output_targets)
      target.in_use = false;
   for (auto& buffer : gd->output_buffers)
      buffer.in_use = false;
   gd->dof_layers_open = false;
   gd->bloom_scene.Reset();
   gd->post_fallback = false;
   gd->output_depth_stencil_engine.Reset();
   gd->scanner_open = false;
   gd->tonemap_target.Reset();
   gd->tonemap_upscaled = false;
   gd->upscaled_scene_filled = false;

   if (!SMAAPredication || gd->frame - gd->smaa_frame > IDLE_RELEASE_FRAMES)
      gd->ReleasePredication();
   if (gd->frame - gd->sharpen_frame > IDLE_RELEASE_FRAMES)
      gd->ReleaseRCAS();

   // From the last resolve's render height to the output: -1 at native resolution, -2 at half, 1 more with XeSS (its guide), vanilla
   // without SR
   float mip_lod_bias = 0.f;
   if (gd->sr_active && gd->render_size.y != 0)
      mip_lod_bias = std::log2(float(gd->render_size.y) / float(std::max(gd->render_size.y, gd->back_buffer_size.y))) - (provider == SR::Type::XeSS ? 0.f : 1.f);
   Resources::Samplers::SetLodBias(data.device, mip_lod_bias);

   // Set again by the next frame's decode. Core publishes it at the end of the present.
   cb_luma_global_settings.GameSettings.VideoActive = 0.f;
   video_decoded.store(false, std::memory_order_relaxed);
   gd->cam_valid_this_frame = false;
   last_counters = std::exchange(counters, {});
   {
      const std::unique_lock lock(gd->map_cache.mutex);
      gd->map_cache.count = 0; // The rings' pointers are captured again next frame
   }
   ++gd->frame;
}

// ---- Settings ----

using Settings::Range;
using Settings::Setting;
using Settings::Sources::Binding;

// For what lasts a session
Settings::Value KeepDefault(const Setting& setting, const Settings::Value&)
{
   return setting.default_value;
}

std::string FormatPercent(const Settings::Value& value)
{
   return std::format("{:.0f}%", std::get<float>(value) * 100.f);
}

std::string FormatPhases(const Settings::Value& value)
{
   const int32_t phases = std::get<int32_t>(value);
   return phases > 0 ? std::to_string(phases) : "Auto";
}

bool IsHdr()
{
   return cb_luma_global_settings.DisplayMode == HDR;
}

const Setting SETTINGS[] = {
#if DEVELOPMENT
   {
      .key = "HDRFix",
      .label = "HDR Fix",
      .tooltip = "Luma's display mapping of the game's HDR (a C-infinity rolloff to the peak, paper white, UI white). Off = the game's own HDR.",
      .category = "HDR",
      .game_table = "HDR",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.HDRFix},
      .live = true,
   },
   {
      .key = "HDRGammaCorrection",
      .label = "Gamma Correction",
      .tooltip = "Shows the shadows and the UI as a gamma 2.2 SDR display would, as the game was mastered.",
      .category = "HDR",
      .game_table = "HDR",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.GammaCorrection},
      .live = true,
   },
#endif
   {
      .key = "RenderScale",
      .label = "Render Scale (%)",
      .tooltip = "The resolution the game renders at, upscaled by DLSS/FSR/XeSS. Replaces the game's Resolution Scale while they run.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 1.f,
      .range = Range{MIN_RENDER_SCALE, 1.f},
      .format = FormatPercent,
      .source = Binding{&RenderScale},
   },
   {
      .key = "SRJitterPhases",
      .label = "Halton Phases",
      .tooltip = "How many jitter positions DLSS/FSR/XeSS cycle through before repeating.\nAuto = the upscaler's own count for the current Render Scale.\nFewer phases flicker less on still images, more phases resolve finer detail.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0,
      .range = Range{0, MAX_SR_JITTER_PHASES},
      .format = FormatPhases,
      .source = Binding{&SRJitterPhases},
      .live = true,
   },
   {
      .key = "SMAAEnable",
      .label = "SMAA Enable",
      .tooltip = "Replaces the game's FXAA with SMAA (only active when in-game Anti-Aliasing is set to FXAA).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = true,
      .source = Binding{&SMAAEnable},
      .live = true,
   },
   {
      .key = "RCASSharpness",
      .label = "RCAS Sharpness",
      .tooltip = "Sharpening applied on top of SMAA or DLSS/FSR/XeSS (0 = off).",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&RCASSharpness},
      .live = true,
   },
#if DEVELOPMENT || TEST
   {
      .key = "SMAAPredication",
      .label = "SMAA Predication",
      .tooltip = "Finds edges by geometry (scene depth) as well as by brightness.\nKeeps textures sharp while still antialiasing real silhouettes.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Test,
      .default_value = true,
      .source = Binding{&SMAAPredication},
      .live = true,
   },
   {
      .key = "SMAAPredicationTolerance",
      .label = "SMAA Predication Tolerance",
      .tooltip = "How far a surface may deviate from its local plane before it counts as an edge,\nas a fraction of view depth. Lower = more edges.",
      .category = "Anti-Aliasing",
      .game_table = "AntiAliasing",
      .visibility = Settings::Visibility::Test,
      .default_value = 0.02f,
      .range = Range{0.002f, 0.2f},
      .format = "%.3f",
      .source = Binding{&SMAAPredTolerance},
      .live = true,
   },
#endif
   {
      .key = "Exposure",
      .label = "Exposure",
      .tooltip = "Overall image brightness (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&Exposure},
      .live = true,
   },
   {
      .key = "Contrast",
      .label = "Contrast",
      .tooltip = "Overall image contrast, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Contrast},
      .live = true,
      .is_visible = IsHdr,
   },
   {
      .key = "Saturation",
      .label = "Saturation",
      .tooltip = "Color saturation, HDR only (1 = vanilla).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.Saturation},
      .live = true,
      .is_visible = IsHdr,
   },
   {
      .key = "HighlightDechroma",
      .label = "Highlights Desaturation",
      .tooltip = "How far the brightest sources fade to neutral white, HDR only (0 = keep color at any brightness).",
      .category = "Grade",
      .game_table = "Grade",
      .default_value = 0.f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.HighlightDechroma},
      .live = true,
      .is_visible = IsHdr,
   },
   {
      .key = "BloomIntensity",
      .label = "Bloom Intensity",
      .tooltip = "Bloom strength (1 = vanilla, 0 = none).",
      .category = "Bloom",
      .game_table = "Bloom",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&BloomIntensity},
      .live = true,
   },
   {
      .key = "VignetteIntensity",
      .label = "Vignette Intensity",
      .tooltip = "Scales the game's vignette darkening (1 = vanilla, 0 = none).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&VignetteIntensity},
      .live = true,
   },
   {
      .key = "FilmGrainIntensity",
      .label = "Film Grain Intensity",
      .tooltip = "Scales the game's film grain (1 = vanilla, 0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&FilmGrainIntensity},
      .live = true,
   },
   {
      .key = "ChromaticAberrationIntensity",
      .label = "Chromatic Aberration Intensity",
      .tooltip = "Scales the game's color fringing toward the screen edges (1 = vanilla, 0 = none).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 1.f,
      .range = Range{0.f, 2.f},
      .source = Binding{&ChromaticAberrationIntensity},
      .live = true,
   },
   {
      .key = "VideoAutoHDREnable",
      .label = "Video AutoHDR",
      .tooltip = "Adds HDR highlights to pre-rendered videos (HDR only).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDREnable},
      .live = true,
   },
   {
      .key = "VideoAutoHDRBoost",
      .label = "Video HDR Boost",
      .tooltip = "Video highlight strength (0 = off).",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = 0.5f,
      .range = Range{0.f, 1.f},
      .source = Binding{&cb_luma_global_settings.GameSettings.VideoAutoHDRBoost},
      .live = true,
   },
   {
      .key = "Dithering",
      .label = "Dithering",
      .tooltip = "Reduces gradient banding.",
      .category = "Effects",
      .game_table = "Effects",
      .default_value = true,
      .source = Binding{&cb_luma_global_settings.GameSettings.Dithering},
      .live = true,
   },
   {
      .key = "HideGameplayUI",
      .label = "Hide Gameplay UI",
      .tooltip = "Disables the in-game UI.",
      .category = "UI",
      .game_table = "UI",
      .default_value = false,
      .source = Binding{&cb_luma_global_settings.GameSettings.HideUI},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "DisableTAASharpening",
      .label = "Disable Native TAA Sharpening",
      .tooltip = "The game's TAA sharpens its output in tiles, which boosts leftover noise and leaves a faint grid. This turns it off, for a cleaner image.\nDLSS / FSR / XeSS never use it.",
      .category = "Fixes",
      .game_table = "Fixes",
      .default_value = false,
      .source = Binding{&DisableTAASharpening},
      .live = true,
   },
   {
      .key = "ImproveTAAJitter",
      .label = "Fix Native TAA Jitter",
      .tooltip = "The game's TAA samples each pixel in a clumped pattern, so still images flicker. This spreads the samples evenly, for a steadier image.\nDLSS / FSR / XeSS always use their own fix.",
      .category = "Fixes",
      .game_table = "Fixes",
      .default_value = true,
      .source = Binding{&ImproveTAAJitter},
      .live = true,
   },
#if DEVELOPMENT
   {
      .key = "MVFlipX",
      .label = "MV Flip X",
      .tooltip = "Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&MVFlipX},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVFlipY",
      .label = "MV Flip Y",
      .tooltip = "Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&MVFlipY},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "MVScaleMult",
      .label = "MV Scale Mult",
      .tooltip = "Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = 1.f,
      .range = Range{0.25f, 4.f},
      .source = Binding{&MVScaleMult},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "JitterFlipX",
      .label = "Jitter Flip X",
      .tooltip = "Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = false,
      .source = Binding{&JitterFlipX},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "JitterFlipY",
      .label = "Jitter Flip Y",
      .tooltip = "Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&JitterFlipY},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "HaltonJitter",
      .label = "Halton Jitter With SR",
      .tooltip = "Off = the game's own jitter table. Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&HaltonJitter},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "HaltonJitterNativePhases",
      .label = "Halton Phases With The Game's TAA",
      .tooltip = "What Fix Native TAA Jitter uses. Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = 4,
      .range = Range{1, 64},
      .source = Binding{&HaltonJitterNativePhases},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "AOOutputSize",
      .label = "AO At The Output Size",
      .tooltip = "While upscaling. Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = true,
      .source = Binding{&AOOutputSize},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "EngineAAMode",
      .label = "Engine AA Mode",
      .tooltip = "PostProcessAAMode (-1 = the game's): None 0, FxaaLow 1, FxaaMedium 2, FxaaHigh 3, FxaaCompute 4, FxaaComputeExtreme 5, Smaa1x 6, SmaaT2x 7, TemporalAA 8. Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = -1,
      .range = Range{-1, 8},
      .source = Binding{&DevEngineAaMode},
      .live = true,
      .save_value = KeepDefault,
   },
   {
      .key = "EngineResampleMode",
      .label = "Engine Resample Mode",
      .tooltip = "The present's upscale filter (-1 = the game's): Point 0, Linear 1, Bicubic 2, Lanczos 3, LanczosSeparable 4, BicubicSharp 5, BicubicSharpSeparable 6. Not saved.",
      .category = "Development",
      .game_table = "Development",
      .visibility = Settings::Visibility::Development,
      .default_value = -1,
      .range = Range{-1, 6},
      .source = Binding{&DevEngineResampleMode},
      .live = true,
      .save_value = KeepDefault,
   },
#endif
};

using Reason = std::optional<std::string>;

Reason RequiresSR()
{
   return SR::IsActive() ? Reason() : "Needs DLSS, FSR, XeSS or Luma TAA.";
}

Reason SharpnessDisabled()
{
   return Settings::Get<bool>("SMAAEnable") || SR::IsActive() ? Reason() : "Enable SMAA or Super Resolution first.";
}

Reason VideoBoostDisabled()
{
   return Settings::Get<bool>("VideoAutoHDREnable") ? Reason() : "Enable Video AutoHDR first.";
}

Reason SharpeningFixDisabled()
{
   return SR::IsActive() ? "Super Resolution never uses the game's sharpening." : Reason();
}

Reason JitterFixDisabled()
{
   return SR::IsActive() ? "Super Resolution uses its own jitter." : Reason();
}

#if DEVELOPMENT || TEST
Reason RequiresSMAA()
{
   return Settings::Get<bool>("SMAAEnable") ? Reason() : "Enable SMAA first.";
}
#endif

#if DEVELOPMENT
Reason RequiresHDRFix()
{
   return Settings::Get<bool>("HDRFix") ? Reason() : "Enable HDR Fix first.";
}
#endif

const Settings::Compatibility::Rule RULES[] = {
   {.id = "mea_render_scale", .setting = "RenderScale", .check = RequiresSR},
   {.id = "mea_phases", .setting = "SRJitterPhases", .check = RequiresSR},
   {.id = "mea_rcas", .setting = "RCASSharpness", .check = SharpnessDisabled},
   {.id = "mea_video", .setting = "VideoAutoHDRBoost", .check = VideoBoostDisabled},
   {.id = "mea_sharpening", .setting = "DisableTAASharpening", .check = SharpeningFixDisabled},
   {.id = "mea_jitter", .setting = "ImproveTAAJitter", .check = JitterFixDisabled},
#if DEVELOPMENT || TEST
   {.id = "mea_predication", .setting = "SMAAPredication", .check = RequiresSMAA},
   {.id = "mea_predication_tolerance", .setting = "SMAAPredicationTolerance", .check = RequiresSMAA},
#endif
#if DEVELOPMENT
   {.id = "mea_gamma", .setting = "HDRGammaCorrection", .check = RequiresHDRFix},
#endif
};

void DrawSettings(DeviceData& data)
{
   if (data.game->failed_provider != SR::Type::None)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "The upscaler failed (see Luma.log): the game's TAA runs until another one is picked.");
   else if (data.game->sr_active && data.game->scene && !data.game->taa_detected)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "DLSS, FSR, XeSS and Luma TAA need Anti-Aliasing set to TAA in the game's video settings.");
   if (data.game->fg_active && data.game->scene && data.game->frame - data.game->fg_inputs_frame > MAX_FG_MISSING_FRAMES)
      UI::Widgets::Banner(UI::Widgets::Tone::Warning, "Frame Generation needs Anti-Aliasing set to TAA, or Motion Blur on, in the game's video settings.");
}

#if DEVELOPMENT
void DrawDevelopment(DeviceData& data)
{
   const auto& gd = *data.game;
   const auto state = [](const uint8_t* settings, bool rejected) { return settings ? "found" : (rejected ? "unknown layout" : "not found"); };
   UI::Widgets::Property("Engine settings", std::format("WorldRender {}, Render {}, jitter table {}", state(world_render_settings, world_render_settings_rejected), state(game_render_settings, game_render_settings_rejected), FindJitterTable().begin ? "found" : "not found"));
   UI::Widgets::Property("Camera", std::format("jitter {:.6f} {:.6f} clip, near {:.3f}, m11 {:.3f}", gd.cam_jitter_clip_x, gd.cam_jitter_clip_y, gd.cam_near, gd.cam_proj_m11));
   UI::Widgets::Property("Scene", std::format("render {}x{}, output {}x{}, exposure {:.4f}", gd.render_size.x, gd.render_size.y, gd.back_buffer_size.x, gd.back_buffer_size.y, scene_exposure));
   UI::Widgets::Property("Game HDR request (NVAPI)", std::format("{} (-1 = none)", NvapiHdr::requested_hdr.load()));
}

void RegisterCounters()
{
   const auto& c = last_counters;
   const std::pair<std::string_view, const uint32_t*> values[] = {
      {"engine.aa_mode", &DevEngineAaModeValue},
      {"engine.resample_mode", &DevEngineResampleModeValue},
      {"taa.resolves", &c.taa_resolves},
      {"taa.dof_resolves", &c.dof_resolves},
      {"camera.gbuffer", &c.camera_gbuffer},
      {"camera.scene_vs", &c.camera_scene_vs},
      {"camera.probe", &c.camera_probe},
      {"camera.misses", &c.camera_misses},
      {"handoff.cs", &c.handoff_cs},
      {"handoff.incompatible", &c.handoff_incompatible},
      {"handoff.u2_r11g11b10", &c.u2_r11g11b10},
      {"sr.draws", &c.sr_draws},
      {"sr.failures", &c.sr_failures},
      {"sr.exposure_misses", &c.exposure_misses},
      {"fxaa.draws", &c.fxaa_draws},
      {"smaa.draws", &c.smaa_draws},
      {"rcas.draws", &c.rcas_draws},
      {"upscale.tonemaps", &c.tonemaps_upscaled},
      {"upscale.motion_blurs", &c.motion_blurs_upscaled},
      {"upscale.post_failures", &c.post_pass_failures},
      {"upscale.dof_composites", &c.dof_composites_upscaled},
      {"upscale.bloom_pyramids", &c.bloom_pyramids_upscaled},
      {"upscale.blooms", &c.blooms_upscaled},
      {"upscale.scanner_passes", &c.scanner_passes_upscaled},
      {"upscale.post_blurs", &c.post_blurs_upscaled},
      {"upscale.twin_draws", &c.twin_draws},
      {"upscale.structure_counts", &c.structure_counts_redirected},
      {"upscale.stretched", &c.tonemaps_stretched},
      {"upscale.redirects", &c.tonemap_redirects},
      {"ao.output_size_passes", &c.ao_output_size_passes},
      {"ao.output_size_aborts", &c.ao_output_size_aborts},
      {"fg.inputs_resolve", &c.fg_inputs_resolve},
      {"fg.inputs_motion_blur", &c.fg_inputs_motion_blur},
      {"fg.inputs_failures", &c.fg_inputs_failures},
      {"fg.cameras", &c.fg_cameras},
      {"fg.hudless", &c.fg_hudless},
   };
   for (const auto& [name, value] : values)
      Trace::RegisterCounter(name, value);
   Trace::RegisterCounter("taa.resolves_deferred", &deferred_taa_resolves);
   Trace::RegisterValue("sr.exposure", [] { return double(scene_exposure); });
   Trace::RegisterValue("hdr.requested", [] { return double(NvapiHdr::requested_hdr.load()); });
}
#endif

constexpr std::string_view DESCRIPTION =
   "Luma for \"Mass Effect: Andromeda\" is developed by DristoforColumb and is open source and free.\n"
   "It replaces the game's TAA with DLSS, FSR 3/4, XeSS or Luma TAA upscaling and its FXAA with SMAA, and adds DLSS, FSR and XeSS frame generation, plus 16x anisotropic filtering and a fix for the game's TAA jitter.\n"
   "With the game's HDR enabled it also replaces the native HDR tonemap with a higher quality one.\n"
   "Set Anti-Aliasing in the game's video settings to TAA for DLSS, FSR, XeSS and Luma TAA, or to FXAA for SMAA.\n"
   "Do NOT run another HDR mod (e.g. RenoDX) alongside it.\n"
   "Thanks to the Luma team and contributors.\n"
   "If you enjoy it, consider donating.";
constexpr std::string_view CREDITS[] = {"DristoforColumb", "RenoDX (HDR tonemap method)", "SMAA (Iryoku)", "AMD FidelityFX (RCAS + FSR)", "NVIDIA NGX (DLSS)", "Intel XeSS"};
constexpr Game::Link LINKS[] = {{"Buy DristoforColumb a Coffee on ko-fi", "https://ko-fi.com/dristoforcolumb"}, {"Join our \"HDR Den\" Discord", "https://discord.gg/J9fM3EVuEZ"}, {"Contribute on Github", "https://github.com/Filoppi/Luma-Framework"}};
} // namespace

void Luma::Game::Init()
{
   SetInfo({.version = "2.0.0", .description = DESCRIPTION, .credits = CREDITS, .links = LINKS});
   // Settings in Development builds only
   cb_luma_global_settings.GameSettings.HDRFix = 1.f;
   cb_luma_global_settings.GameSettings.GammaCorrection = 1.f;
   Settings::Register(SETTINGS);
   Settings::Compatibility::Register(RULES);
   // Paper white is the user's, not the OS reference level
   Settings::SetDefault(Display::Keys::LINK_OS_WHITE_LEVEL, false);

   const Shaders::Files::CustomShader custom_shaders[] = {
      {.name = "MEA_DepthExtract", .file = "Luma_MEA_DepthExtract.hlsl", .target = "cs_5_0"},
      // The SR output hand-off into the resolve's u2/u3
      {.name = "MEA_CopyColor", .file = "Luma_MEA_CopyColor.hlsl", .target = "cs_5_0", .entry = "copy_color_cs"},
      {.name = "MEA_CopyColorHistory", .file = "Luma_MEA_CopyColor.hlsl", .target = "cs_5_0", .entry = "copy_color_history_cs"},
      // The engine's SSAO pixel shaders at the output size (see "RunOutputSizedAOPass")
      {.name = "MEA_SSAO_VS", .file = "Luma_MEA_SSAO_VS.hlsl", .target = "vs_5_0"},
      {.name = "MEA_ScaleCoC", .file = "Luma_MEA_ScaleCoC.hlsl", .target = "ps_5_0"},
      {.name = "MEA_ScaleArray_PS", .file = "Luma_MEA_ScaleArray.hlsl", .target = "ps_5_0", .entry = "scale_ps"},
      {.name = "MEA_ScaleArray_CS", .file = "Luma_MEA_ScaleArray.hlsl", .target = "cs_5_0", .entry = "scale_cs"},
      {.name = "MEA_ResampleDepthStencil", .file = "Luma_MEA_ResampleDepthStencil.hlsl", .target = "ps_5_0"},
   };
   for (const auto& shader : custom_shaders)
      Shaders::Files::AddCustom(shader);
   Effects::SMAA::SetFeatures({.morphological_edges = true, .edgeness_predication = true});

   // The replaced presents encode the HDR output (PQ BT.2020) and compose the UI at its own paper white, so composition passes the
   // image through: the game's SDR back buffer until it asks for HDR (see "UpdateGameHdr"). No texture upgrades: its buffers are HDR.
   SetOptions({
      .cbuffers = {.settings_slot = 13, .data_slot = 12},
      .smaa = true,
      .samplers = {.upgrade = true},
      .swapchain = {.mode = Display::Swapchain::Mode::Mirror, .hdr_output = Display::Swapchain::OutputMode::Hdr10, .auto_source = Display::Swapchain::AutoSource::Game, .borderless = true},
      .composition = {.post_process_space = 0, .early_display_encoding = false, .vanilla_encoding = 0, .gamma_correction = 1, .ui_draw_type = 1},
      .sr = {.enable = true, .hdr = true, .inverted_depth = true, .mvs_jittered = false, .auto_exposure = false},
      .fg = {.enable = true},
      .device_data = GameDeviceDataType::Of<GameDeviceData>(),
      .notifications = {.silent_asserts = true},
      .supported_apis = {Api::D3D11},
   });

   Events events = {.on_init_device = OnInitDevice, .on_init_swapchain = OnInitSwapchain, .on_present = OnPresent, .on_draw_settings = DrawSettings};
#if DEVELOPMENT
   events.on_draw_development = DrawDevelopment;
   RegisterCounters();
#endif
   SetEvents(events);
   SetEvents(D3D11::Events{
      .on_resource_destroyed = OnResourceDestroyed,
      .on_map = OnMap,
      .on_copy_structure_count = OnCopyStructureCount,
      .on_clear_render_target_view = OnClearRenderTargetView,
      .on_variant_draw = OnVariantDraw,
      .on_draw_or_dispatch = OnDrawOrDispatch,
   });
#if DEVELOPMENT
   static constexpr uint32_t GBUFFER_VS[] = {GBUFFER_VS_A, GBUFFER_VS_B};
   static constexpr uint32_t LINEAR_DEPTHS[] = {LINEAR_DEPTH};
   static constexpr uint32_t PRESENTS[] = {PRESENT_VS};
   static constexpr uint32_t FXAAS[] = {FXAA};
   static constexpr uint32_t VIDEOS[] = {VIDEO_DECODE};
   static constexpr std::pair<std::string_view, std::span<const uint32_t>> NAMES[] = {
      {"TAA Resolve", TAA_RESOLVE},
      {"TAA Resolve (DOF)", TAA_RESOLVE_DOF},
      {"Tonemap", TONEMAP},
      {"Motion Blur", MOTION_BLUR},
      {"DOF Composite", DOF_COMPOSITE},
      {"Bloom Pyramid", BLOOM_PYRAMID},
      {"Scanner", SCANNER},
      {"G-buffer VS (camera)", GBUFFER_VS},
      {"Linear Depth", LINEAR_DEPTHS},
      {"Present VS", PRESENTS},
      {"FXAA", FXAAS},
      {"Video Decode", VIDEOS},
   };
   for (const auto& [name, hashes] : NAMES)
      Shaders::Database::SetDebugName(name, hashes);
#endif
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
   return Luma::DllMain(module, reason, reserved);
}
