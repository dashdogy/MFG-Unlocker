// router.2: a network's picture of the render size, as one of another size (dlss_memory.cpp). dlss_memory_resize.generated.h comes from it with
//   generate_dlss_memory_shaders.py
#define ROOT "RootConstants(num32BitConstants=4, b0), DescriptorTable(UAV(u0, numDescriptors=2))"
cbuffer Sizes : register(b0) { uint2 gTo; uint2 gFrom; };
#if defined(SIGNED)
RWTexture2D<snorm float4> gSource : register(u0);
RWTexture2D<snorm float4> gTarget : register(u1);
#else
RWTexture2D<float4> gSource : register(u0);
RWTexture2D<float4> gTarget : register(u1);
#endif

[RootSignature(ROOT)]
[numthreads(8, 8, 1)]
void Resize(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= gTo)) return;
    const float2 at = (id.xy + 0.5) * float2(gFrom) / float2(gTo) - 0.5;
    const int2 low = clamp(int2(floor(at)), int2(0, 0), int2(gFrom) - 1), high = min(low + 1, int2(gFrom) - 1);
    const float2 part = saturate(at - floor(at));
    gTarget[id.xy] = lerp(lerp(gSource[low], gSource[int2(high.x, low.y)], part.x), lerp(gSource[int2(low.x, high.y)], gSource[high], part.x), part.y);
}
