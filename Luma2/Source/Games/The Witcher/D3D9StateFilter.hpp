#pragma once

#include <cstdint>

// Drops the game's redundant D3D9 state calls before dgVoodoo translates them: D3DX effect passes re-apply their whole state, mostly with
// the values already bound (about 70% of a frame's state calls, 2026-12-21). Hooks the device's methods (dgVoodoo's D3D9.dll).
// A shadow of what the device holds skips a set that changes nothing. It's dropped whenever the device state changes outside the
// filtered calls: Reset, a state block's Apply, another device, and every present (a device recreated at the same address keeps at most
// one frame of stale filtering). Calls between BeginStateBlock and EndStateBlock are recorded, so they pass.
// No lock: the game sets states and presents on its main thread.
namespace D3D9StateFilter {
#if DEVELOPMENT
// The A/B toggle (0 or 1). Off forwards every call (the shadow keeps tracking, so it's valid when turned on again).
extern int32_t Enabled;

struct Totals
{
   uint32_t forwarded = 0;
   uint32_t dropped = 0;
};

// The last frame's
Totals GetTotals();
// The calls forwarded to dgVoodoo and dropped in the last frame, per method, for the trace
void RegisterCounters();
#endif

// Once, on the game's render thread, at its first present (its device exists by then). False if the game's device wasn't found (another
// exe build) or a method couldn't be hooked: nothing is filtered then, as the state hooks need the invalidating ones.
bool Install();
// At every present, on the render thread
void EndFrame();
} // namespace D3D9StateFilter
