// "Luma_Copy_PS" for an output that is only written by dispatches
Texture2D<float4> sourceTexture : register(t0);
RWTexture2D<float4> targetTexture : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 vDispatchThreadId : SV_DispatchThreadID)
{
	uint2 size;
	sourceTexture.GetDimensions(size.x, size.y);
	// The target can be larger
	if (any(vDispatchThreadId.xy >= size))
		return;
	targetTexture[vDispatchThreadId.xy] = sourceTexture.Load(int3(vDispatchThreadId.xy, 0));
}
