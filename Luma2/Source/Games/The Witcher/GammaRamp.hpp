#pragma once

#include <windows.h>

#include <cstdint>

// The game's gamma slider is a GDI SetDeviceGammaRamp on the desktop DC (djinni 0x9CA400), not D3D9's, so dgVoodoo never sees it, and the
// OS ramp distorts HDR output. The hook swallows the game's ramps and hands their exponent to the display map ("GammaRampExponent").
// Luma's own calls and ramps of another form pass through.
namespace GammaRamp {
using Ramp = WORD[3][256];

// The game's ramp is R = G = B, ramp[i] = trunc(255 * (i / 255)^g) << 8: its g, or 0 for any other ramp
float GetExponent(const Ramp& ramp);

// In Init: no dll load
void DeclareHook();
// Once, at the first present: the desktop ramp goes back to identity (one already there was left by a crash; the game's own never reach it)
void ResetDesktop();
// The last ramp's the game set, 1 before one
float GetGameExponent();
#if DEVELOPMENT
extern uint32_t Swallowed; // The game's ramps kept off the OS
#endif
} // namespace GammaRamp
