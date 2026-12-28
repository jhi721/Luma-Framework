#pragma once

#include <cstdint>

// The game's gamma slider is a GDI SetDeviceGammaRamp on the desktop DC (djinni 0x9CA400), not D3D9's, so dgVoodoo never sees it, and the
// OS ramp distorts HDR output. The hook swallows the game's ramps and hands their exponent to the display map ("GammaRampExponent").
// Luma's own calls and ramps of another form pass through.
namespace GammaRamp {
// In Init: no dll load
void DeclareHook();
// The desktop ramp goes back to identity
void ResetDesktop();
// The same, once at the first present, but only for a ramp of the game's form, which a crash without Luma can leave there. Any other one is
// the monitor's calibration.
void ResetLeftover();
// The exponent of the last ramp the game set, 1 before the first
float GetGameExponent();
#if DEVELOPMENT
extern uint32_t Swallowed; // The game's ramps kept off the OS
#endif
} // namespace GammaRamp
