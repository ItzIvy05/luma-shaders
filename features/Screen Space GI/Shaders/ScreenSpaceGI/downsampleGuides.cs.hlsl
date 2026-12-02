// half res nrd guides, point picked from the full res texel each half res trace came from
Texture2D<float> srcViewZ : register(t0);
Texture2D<float4> srcNormalRoughness : register(t1);
Texture2D<float2> srcMotion : register(t2);

RWTexture2D<float> outViewZ : register(u0);
RWTexture2D<float4> outNormalRoughness : register(u1);
RWTexture2D<float2> outMotion : register(u2);

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 src = dtid * 2u;
	outViewZ[dtid] = srcViewZ[src];
	outNormalRoughness[dtid] = srcNormalRoughness[src];
	outMotion[dtid] = srcMotion[src];
}
