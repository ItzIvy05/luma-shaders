#include "SnowDeformation/Surface.hlsli"
#include "SnowDeformation/UpdateParams.hlsli"

Texture2D<float> Field : register(t0);
Texture2D<float> BlanketRaise : register(t1);
SamplerState FieldSampler : register(s0);
RWBuffer<float2> Depths : register(u0);

float RaiseAt(float2 windowPosition)
{
	const float2 worldPosition = windowPosition + float2(OriginCell.xy) * Control.z;
	return BlanketRaise.SampleLevel(FieldSampler, worldPosition * (1.0 / (BLANKET_CELL * BLANKET_TEXELS)) + 0.5 / BLANKET_TEXELS, 0) * BlanketFadeAt(windowPosition);
}

float SurfaceAt(float2 windowPosition)
{
	float2 texel = windowPosition / Control.z + float2(OriginCell.xy & (FIELD_TEXELS - 1)) + 0.5;
	float2 fromCentre = abs(windowPosition - Probe.x);
	float fade = 1.0 - saturate((max(fromCentre.x, fromCentre.y) - Probe.y) * Probe.z);
	float field = Field.SampleLevel(FieldSampler, texel / FIELD_TEXELS, 0) * fade;
	uint kind = SurfaceOf(Field.Load(int3((int2)floor(texel) & (FIELD_TEXELS - 1), 0)));
	float raise = RaiseAt(windowPosition);
	float surface = raise + field;
	return BlanketShape.z > 0.5 && kind == SURFACE_SNOW ? BlanketSurface(raise, field) : surface;
}

[numthreads(64, 1, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	const uint i = dispatchID.x;
	if (i >= min((uint)Control.y, (uint)MAX_STAMPS))
		return;

	const float4 stamp = Stamps[i];
	const float4 shape = StampShape[i];
	const float halfLength = max(stamp.z, 1e-3);
	const float2 forward = shape.z > 0.0 ? normalize(shape.xy) : float2(1.0, 0.0);
	const float2 right = float2(-forward.y, forward.x);
	const float halfWidth = shape.z > 0.0 ? max(shape.z, 1e-3) : halfLength;

	float height = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			const float2 offset = (float2(x, y) - 1.5) * (Probe.w / 1.5);
			height += SurfaceAt(stamp.xy + forward * (offset.x * halfLength) + right * (offset.y * halfWidth));
		}
	}
	Depths[i] = float2(max(-height / 16.0, 0.0), RaiseAt(stamp.xy));
}
