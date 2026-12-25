// Run.py's copies have the hashes of the game's Both and LibraryPS in their names
#include "Includes/Core/Common.hlsl"

uint main() : SV_Target0 { return LumaSettings.GamePaperWhiteNits > 0.0 ? 2 : 0; }
