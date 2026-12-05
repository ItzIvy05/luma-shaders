// break map: minute a spot broke in the high 24 bits, hit strength in the low 8, 0 is whole ice
cbuffer BreakParams : register(b0)
{
	int2 Origin;
	int2 PreviousOrigin;
	float Hours;
	float RefreezeHours;
	uint StampCount;
	uint Clear;
	float4 Stamps[32];
};

RWTexture2D<uint> BreakMap : register(u0);

static const int MapSize = 512;
static const uint Whole = 0;
static const uint MaxMinute = 0xFFFFFF;
static const float OpenFraction = 0.5;

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	const int2 local = int2(uint2(int2(id.xy) - Origin) & (MapSize - 1));
	const int2 texel = Origin + local;

	uint packed = BreakMap[id.xy];
	if (Clear || any(texel < PreviousOrigin) || any(texel >= PreviousOrigin + MapSize))
		packed = Whole;

	// w caps a stamp, below one it only cracks the ice and never opens a hole
	const float2 center = float2(local) + 0.5;
	float strength = 0.0;
	float crack = 0.0;
	for (uint i = 0; i < StampCount; i++) {
		const float hit = saturate(1.0 - length(center - Stamps[i].xy) / Stamps[i].z);
		if (Stamps[i].w < 1.0) {
			crack = max(crack, min(hit, Stamps[i].w));
		} else {
			strength = max(strength, hit);
		}
	}

	// cracks only land on whole ice, so walking past a hole leaves it healing as it was
	const float age = Hours - float(packed >> 8) / 60.0;
	if (packed == Whole || age >= RefreezeHours)
		strength = max(strength, crack);
	if (strength <= 0.0) {
		BreakMap[id.xy] = packed;
		return;
	}

	// a hole that is still open keeps its strength, one that is skinning over breaks afresh
	float previous = float(packed & 0xFF) / 255.0;
	if (packed == Whole || age >= RefreezeHours * OpenFraction)
		previous = 0.0;
	const uint minute = min(uint(max(Hours, 0.0) * 60.0), MaxMinute);
	const uint amount = max(uint(round(max(strength, previous) * 255.0)), 1);
	BreakMap[id.xy] = (minute << 8) | amount;
}
