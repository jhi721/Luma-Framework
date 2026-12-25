// ReadbackTest.cpp's shader, compiled to SPIR-V by Run.py
[[vk::binding(0, 0)]] cbuffer LocalConstants : register(b0) { uint4 local_values; } // In video memory

[[vk::binding(1, 0)]] RWByteAddressBuffer output_buffer : register(u1);

[[vk::binding(2, 0)]] cbuffer MappedConstants : register(b2) { uint4 mapped_values; }

[numthreads(64, 1, 1)] void ReadbackCS(uint3 id : SV_DispatchThreadID) {
   output_buffer.Store(id.x * 4, (local_values.x << 16) + (mapped_values.y << 8) + id.x);
}
