// What DOOM Eternal's settings of the ray traced reflections turn on (RayPlan.hpp). Built and run by Check.py. Exit code: the failures.
#include <cmath>
#include <cstdio>

#include "RayPlan.hpp"

namespace {
using DoomEternal::MakeRayPlan;
using DoomEternal::RayPlan;

int failures = 0;

void Check(const char* name, bool passed)
{
   std::printf("%s %s\n", passed ? "ok  " : "FAIL", name);
   failures += !passed;
}

bool Is(RayPlan plan, bool full_size, bool rough)
{
   return plan.full_size == full_size && plan.rough == rough;
}
} // namespace

int main()
{
   Check("without ray tracing the game's rays stay", Is(MakeRayPlan({.can_patch = true, .full_size = true, .rough = true}), false, false));
   Check("without a setting too", Is(MakeRayPlan({.is_traced = true, .can_patch = true}), false, false));
   Check("full size rays alone", Is(MakeRayPlan({.is_traced = true, .can_patch = true, .full_size = true}), true, false));
   Check("rougher surfaces, with the blur", Is(MakeRayPlan({.is_traced = true, .can_patch = true, .full_size = true, .rough = true}), true, true));
   Check("not without the patch, where they would be mirrors", Is(MakeRayPlan({.is_traced = true, .full_size = true, .rough = true}), true, false));
   Check("only with full size rays", Is(MakeRayPlan({.is_traced = true, .can_patch = true, .rough = true}), false, false));
   Check("the limit: 0.4, or the player's own lower one", DoomEternal::GetMinSmoothness(0.65f) == 0.4f && DoomEternal::GetMinSmoothness(0.58f) == 0.4f && DoomEternal::GetMinSmoothness(0.3f) == 0.3f && DoomEternal::GetMinSmoothness(NAN) == 0.4f);
   Check("the limit: never below 0, where there would be no blur", DoomEternal::GetMinSmoothness(-1.f) == 0.f && DoomEternal::GetMinSmoothness(0.f) == 0.f);
   return failures;
}
