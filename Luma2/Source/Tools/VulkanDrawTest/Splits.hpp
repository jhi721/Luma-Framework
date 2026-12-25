#pragma once

#include "Game/Game.hpp"

// LUMA_TEST_SPLIT: the module splits the app's command buffers before each of its draws and dispatches, which must draw as without.
// "calls": only where the app asks (SplitTest.cpp).
void InitSplits(const char* mode);
// The module does it, not the app
bool SplitsCalls();
// Leaves the pass for it. Nothing in the other runs, or where a pass of Luma's couldn't run either.
void SplitBefore(const Luma::Game::Vulkan::Call& call);
// For the draws without an event of their own
Luma::Game::DrawResult SplitCall(const Luma::Game::Vulkan::Call& call);
