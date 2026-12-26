// The light arriving at every surface side of the voxel interior over six cones: cones walks them and records what they meet, hits sums the record.

#include "Common/Math.hlsli"
#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

StructuredBuffer<uint> BrickCoords : register(t0);
StructuredBuffer<uint> CellInfo : register(t1);
Texture3D<uint> BrickMap : register(t2);
ByteAddressBuffer SideArgs : register(t3);
StructuredBuffer<uint> Sides : register(t4);  // InteriorSidesCS
StructuredBuffer<uint> CellRadiance : register(t5);
StructuredBuffer<uint> BrickMip : register(t6);
StructuredBuffer<uint2> HitSpans : register(t7);  // per listed side: its first word in Hits, brick hits | face hits << 16
ByteAddressBuffer Hits : register(t8);            // per side its brick hits (share, brick, direction), then its face hits (face, share) in two words each

RWStructuredBuffer<uint> CellBounce : register(u0);  // RGB9E5, kCellSides per cell; side 1 only where the cell has one
RWStructuredBuffer<uint2> OutHitSpans : register(u1);
RWStructuredBuffer<uint> HitWords : register(u2);
RWByteAddressBuffer OutHits : register(u3);

static const uint kHitsCount = 1;  // HitPass, mirrors InteriorVoxels::HitPass
static const uint kHitsWrite = 2;
static const uint kShareShift = 17;       // below it 14 bits of brick and 3 of direction
static const uint kShareBase = 0x36800u;  // shares are at most 1/4; 15 bits cover 16 powers of two below that
static const uint kSideCones = 5;
static const float kCentreWeight = Math::PI / 4.0;  // one cone along the normal, five at 60 degrees, weights summing to pi
static const float kSideWeight = 3.0 * Math::PI / 20.0;

static const uint kBayer[16] = { 0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5 };

static float3 light = 0;
static uint2 met = 0;
static uint2 hitStart = 0;
static uint2 hitRoom = 0;

uint PackShare(float share)
{
	return (uint)clamp((int)((asuint(share) + 0x800u) >> 12) - (int)kShareBase, 0, 0x7FFF);
}

float4 UnpackShares(uint4 hits)
{
	return asfloat(((hits >> kShareShift) + kShareBase) << 12);
}

// A driver can swap the shader between counting and writing, so what was not counted is not written.
void MeetBrick(uint brick, uint s, float share)
{
	light += share * UnpackRadiance(BrickMip[brick * kMipWords + s]);
	const uint packed = PackShare(share);
	[branch] if (packed != 0)
	{
		[branch] if (HitPass == kHitsWrite && met.x < hitRoom.x)
			OutHits.Store((hitStart.x + met.x) * 4, brick * 8 + s + (packed << kShareShift));
		++met.x;
	}
}

void MeetFace(uint face, float share)
{
	light += share * UnpackRadiance(CellRadiance[face]);
	[branch] if (HitPass == kHitsWrite && met.y < hitRoom.y)
		OutHits.Store2((hitStart.y + met.y * 2) * 4, uint2(face, asuint(share)));
	++met.y;
}

#include "RadianceCascades/VoxelCone.hlsli"

// Every cell looks along its own point within each cone, from a 4x4 pattern across the surface.
float3 ConeDirection(float3 n, uint k, int3 at)
{
	const float3 up = abs(n.z) < 0.9 ? float3(0, 0, 1) : float3(1, 0, 0);
	const float3 tu = normalize(cross(n, up));
	const float3 tv = cross(n, tu);
	float3 dir = n;
	float3 across = tu;
	if (k > 0) {
		const float a = (k - 1) * (Math::TAU / kSideCones);
		dir = normalize(0.5 * n + 0.8660254 * (cos(a) * tu + sin(a) * tv));
		across = -sin(a) * tu + cos(a) * tv;
	}
	const float3 an = abs(n);
	const int3 m = an.x >= an.y && an.x >= an.z ? at.yzx : (an.y >= an.z ? at.zxy : at);
	const uint s = kBayer[((uint)(m.x + k) & 3u) + 4u * ((uint)(m.y + (k >> 2)) & 3u)];
	const float2 p = (float2(s & 3u, s >> 2) + 0.5) * 0.5 - 1.0;
	const bool wide = abs(p.x) > abs(p.y);
	const float r = wide ? p.x : p.y;
	const float phi = wide ? (Math::PI / 4.0) * (p.y / p.x) : Math::PI / 2.0 - (Math::PI / 4.0) * (p.x / p.y);
	return normalize(dir + kConeTan * r * (cos(phi) * across + sin(phi) * cross(dir, across)));
}

// A cone's share of the cosine-weighted hemisphere, scaled by the cosine at its point over the one at its axis.
float ConeWeight(float3 n, float3 dir, uint k)
{
	return k == 0 ? kCentreWeight * saturate(dot(dir, n)) : kSideWeight * saturate(dot(dir, n)) * 2.0;
}

[numthreads(kSideThreads, 1, 1)] void cones(uint entry : SV_DispatchThreadID) {
	if (entry >= SideArgs.Load(kSideCount))
		return;
	const uint side = Sides[entry];
	const uint cell = side / kCellSides;
	const uint info = CellInfo[cell];
	const float3 n = SideNormal(CellFront(info), side % kCellSides);
	const int3 at = CellCoord(BrickCoords[cell / kBrickCells], cell);

	// a voxel off the exposed ones, so no cone passes a thin wall or starts inside a step
	const uint axis = AlongAxis(n);
	uint voxels = CellSolid(info);
	[branch] if (axis < 3)
	{
		const bool up = dot(n, AxisStep(axis)) > 0.0;
		const uint exposed = Exposed(voxels, CellSolid(CellInfoAt(at + (up ? AxisStep(axis) : -AxisStep(axis)))), axis, up);
		voxels = exposed != 0 ? exposed : voxels;
	}
	const float3 origin = GridOrigin + (at * 2 + VoxelCentre(voxels) + n) * kVoxelSize;

	[branch] if (HitPass == kHitsWrite)
	{
		const uint2 span = OutHitSpans[entry];
		hitRoom = uint2(span.y & 0xFFFFu, span.y >> 16);
		hitStart = uint2(span.x, span.x + hitRoom.x);
	}

	float weights = 0;
	[unroll] for (uint k = 0; k <= kSideCones; ++k)
		weights += ConeWeight(n, ConeDirection(n, k, at), k);
	[loop] for (uint cone = 0; cone <= kSideCones; ++cone)
	{
		const float3 dir = ConeDirection(n, cone, at);
		WalkCone(origin, dir, cell, ConeWeight(n, dir, cone) / max(weights, 1e-4));
	}
	CellBounce[side] = PackRadiance(light);

	[branch] if (HitPass == kHitsCount)
	{
		uint start;
		InterlockedAdd(HitWords[0], met.x + met.y * 2, start);
		OutHitSpans[entry] = uint2(start, met.x | (met.y << 16));
	}
}

	[numthreads(kSideThreads, 1, 1)] void hits(uint entry : SV_DispatchThreadID)
{
	if (entry >= SideArgs.Load(kSideCount))
		return;
	const uint2 span = HitSpans[entry];
	const uint bricks = span.y & 0xFFFFu;
	const uint faces = span.y >> 16;
	float3 sum = 0;
	// four reads at once, waiting on memory is most of the cost
	[loop] for (uint i = 0; i < bricks; i += 4)
	{
		const uint4 words = Hits.Load4((span.x + i) * 4);
		const float4 shares = i + uint4(0, 1, 2, 3) < bricks ? UnpackShares(words) : 0.0;
		const uint4 at = ((words >> 3) & ((1u << (kShareShift - 3)) - 1u)) * kMipWords + (words & 7u);
		sum += UnpackRadiance(BrickMip[at.x]) * shares.x;
		sum += UnpackRadiance(BrickMip[at.y]) * shares.y;
		sum += UnpackRadiance(BrickMip[at.z]) * shares.z;
		sum += UnpackRadiance(BrickMip[at.w]) * shares.w;
	}
	[loop] for (uint j = 0; j < faces; j += 2)
	{
		const uint4 words = Hits.Load4((span.x + bricks + j * 2) * 4);
		const bool pair = j + 1 < faces;
		sum += UnpackRadiance(CellRadiance[words.x]) * asfloat(words.y);
		sum += UnpackRadiance(CellRadiance[pair ? words.z : words.x]) * (pair ? asfloat(words.w) : 0.0);
	}
	CellBounce[Sides[entry]] = PackRadiance(sum);
}
