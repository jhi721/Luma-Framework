// Run.py's copy has the hash of the game's HeapTexturesCS in its name
#include "Luma_VariantsTest_Textures.hlsl"

struct HeapPush
{
   uint64_t target;
};

[[vk::push_constant]] HeapPush push;

[numthreads(1, 1, 1)] void main() { vk::RawBufferStore<uint>(push.target, CheckTextures()); }
