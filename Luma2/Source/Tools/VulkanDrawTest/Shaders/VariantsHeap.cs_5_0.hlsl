// Run.py's copy has the hash of the game's HeapCS in its name
#include "Includes/Core/Common.hlsl"

struct HeapPush
{
   uint64_t target;
};

[[vk::push_constant]] HeapPush push;

[numthreads(1, 1, 1)] void main() { vk::RawBufferStore<uint>(push.target, LumaSettings.GamePaperWhiteNits > 0.0 ? 2 : 0); }
