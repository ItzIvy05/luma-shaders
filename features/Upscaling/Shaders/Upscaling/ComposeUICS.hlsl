Texture2D<float4> Scene : register(t0);
Texture2D<float4> UI : register(t1);

RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const float4 ui = UI[dispatchID.xy];
	Output[dispatchID.xy] = float4(ui.rgb + (1.0 - ui.a) * Scene[dispatchID.xy].rgb, 1.0);
}
