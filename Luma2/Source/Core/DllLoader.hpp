#pragma once

#include <Windows.h>

namespace Luma {
namespace Loader {
// Attach calls `prepare` once the log can be used, before the game can ask for Luma's exports. A build in place of a system dll can change them there.
// Call this from a static initializer, as they run before DllMain.
void SetPrepareExports(void (*prepare)());
// From DllMain, under the loader lock. Last, loads ReShade if it's next to Luma (ReShade::Load).
void Attach(HMODULE module);
// From DllMain, under the loader lock (Startup::Unload). Nothing at process exit.
void Detach(bool is_process_terminating);
} // namespace Loader
} // namespace Luma
