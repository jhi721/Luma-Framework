#pragma once

#include <cstdint>
#include <string>
#include <vector>

// MSAA alpha to coverage for alpha tested materials, by patching their pixel shaders' clip. First written for Mirror's Edge, also
// used by Bayonetta and MGR:R: all run through dgVoodoo, whose translation of a D3D9 clip(alpha - k) (or texkill) is
// "add rD, rS.c, l(-k, -k, -k, -k)" (MGR:R: "mad rD, a, b, l(-k, ...)") -> lt -> discard_nz.
namespace Luma {
namespace Effects {
namespace MotionVectors {
namespace Coverage {
// The clip value's sharpened alpha c = saturate(d / fwidth(d) + 0.5) (Golus; the plain alpha would thin cut-outs out), right after
// the add, and oMask = the first n = floor(c * samples + 0.5) samples. oMask rather than A2C: the alpha output may carry other
// data (Mirror's Edge's scene alpha is the linear depth). The clip's value is then replaced by n - 0.5, so only an empty mask
// discards and coverage ramps 0..1 across the vanilla edge (thin wires keep their weight). When something else reads that value
// the discard is left as it was (`inward only`: c >= 0.5 where a pixel is kept, edges soften inward). A material's passes that
// share the clip get the same mask, which keeps a light pass off the samples its base pass left out.
// Only thresholds k in (`min_threshold`, 1) count as a clip: a near-zero one skips invisible texels of blended draws rather than
// cutting out a shape. Empty, with `error`, for any other shader (`no clip...` for the expected refusals).
// `alpha_ref`: without such a clip, dgVoodoo's fixed function alpha test (D3D9 ALPHATESTENABLE, The Witcher's materials) counts too:
// "mad rA.c, a, l(255), l(0.0001)" -> "ftou rA.c, rA.c" -> "uge rD, cb.ref, rA.c" -> discard_nz rD, so a pixel is kept where
// floor(a * 255 + 0.0001) > ref. Its distance d = a * 255 + 0.0001 - (ref + 1) is taken after the mad; inward only (the discard
// tests the integer, which the patch leaves as it was).
std::vector<uint8_t> PatchPixelShader(const uint8_t* code, size_t size, std::string* error, float min_threshold = 0.f, bool alpha_ref = false);
} // namespace Coverage
} // namespace MotionVectors
} // namespace Effects
} // namespace Luma
