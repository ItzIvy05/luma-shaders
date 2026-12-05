// baked once at load: slice 0 shards cut along the crack art, slice 1 the snow drift field, slice 2 ice haze and normal, slice 3 distance to the crack centre lines, their strength and the way to them
#include "Common/Random.hlsli"

cbuffer BakeParams : register(b0)
{
	uint Step;
};

Texture2D<float4> CrackTexture : register(t0);
Texture2D<float4> IceTexture : register(t1);
Texture2D<float4> IceNormalTexture : register(t2);

RWTexture2D<uint> Label : register(u0);
RWTexture2D<uint> Source : register(u1);
RWTexture2D<uint> Target : register(u2);
RWByteAddressBuffer Sums : register(u3);
RWTexture2DArray<float4> Detail : register(u4);

static const int Size = 1024;
static const float TexelsPerUnit = 4.0;
static const int ShardCells = 24;
static const float CrackLimit = 0.12;
static const uint None = 0xFFFFFFFF;
static const int DriftCells = 32;
static const uint DriftOctaves = 3;
static const int2 Sides[4] = { int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1) };

int2 Wrap(int2 texel)
{
	return texel & (Size - 1);
}

uint Index(int2 texel)
{
	return uint(texel.y * Size + texel.x);
}

int2 Texel(uint index)
{
	return int2(index % Size, index / Size);
}

// shortest way round the tile
float2 Offset(float2 delta)
{
	return delta - Size * round(delta / Size);
}

// game textures can be any size, read them at tile scale
uint2 Scaled(Texture2D<float4> source, uint2 texel)
{
	uint width;
	uint height;
	source.GetDimensions(width, height);
	return texel * uint2(width, height) / Size;
}

float CrackAlpha(int2 texel)
{
	return CrackTexture.Load(int3(Scaled(CrackTexture, uint2(Wrap(texel))), 0)).a;
}

// centre line of a crack stroke: brightest across it, the strict side keeps flat tops one texel wide
bool IsCrackRidge(int2 texel)
{
	const float crack = CrackAlpha(texel);
	if (crack <= CrackLimit)
		return false;
	const bool acrossX = crack >= CrackAlpha(texel - int2(1, 0)) && crack > CrackAlpha(texel + int2(1, 0));
	const bool acrossY = crack >= CrackAlpha(texel - int2(0, 1)) && crack > CrackAlpha(texel + int2(0, 1));
	return acrossX || acrossY;
}

float3 CellSeed(int2 cell, uint salt)
{
	return float3(Random::pcg3d(uint3(asuint(cell), salt))) / 4294967295.0;
}

// voronoi wraps with the tile so shards do not seam
uint ShardCell(int2 texel)
{
	const float2 p = (float2(texel) + 0.5) * (float(ShardCells) / Size);
	const float2 base = floor(p);
	float nearest = 1e9;
	uint cellId = 0;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			const int2 cell = int2(base) + int2(x, y);
			const int2 wrapped = int2(uint2(cell + ShardCells) % uint(ShardCells));
			const float2 offset = float2(cell) + CellSeed(wrapped, 0x5A2D).xy - p;
			const float distanceSq = dot(offset, offset);
			if (distanceSq < nearest) {
				nearest = distanceSq;
				cellId = uint(wrapped.y * ShardCells + wrapped.x);
			}
		}
	}
	return cellId;
}

float Hash(int2 cell, int period)
{
	// cells are never negative here
	const uint2 wrapped = uint2(cell) % uint(period);
	return float(Random::pcg2d(wrapped).x) / 4294967295.0;
}

float TileNoise(float2 p, int period)
{
	const float2 cell = floor(p);
	const float2 f = p - cell;
	const float2 u = f * f * (3.0 - 2.0 * f);
	const int2 c = int2(cell);
	const float a = Hash(c, period);
	const float b = Hash(c + int2(1, 0), period);
	const float d = Hash(c + int2(0, 1), period);
	const float e = Hash(c + int2(1, 1), period);
	return lerp(lerp(a, b, u.x), lerp(d, e, u.x), u.y);
}

float TileFbm(float2 p, int period)
{
	float sum = 0.0;
	float total = 0.0;
	float amplitude = 0.5;
	int scale = 1;
	[unroll] for (uint i = 0; i < DriftOctaves; i++)
	{
		sum += amplitude * TileNoise(p * scale + i * 17.0, period * scale);
		total += amplitude;
		scale *= 2;
		amplitude *= 0.5;
	}
	return sum / total;
}

// crack art texels are walls, every other texel starts as its own shard
[numthreads(8, 8, 1)] void Seed(uint3 id : SV_DispatchThreadID)
{
	const float crack = CrackTexture.Load(int3(Scaled(CrackTexture, id.xy), 0)).a;
	Source[id.xy] = ShardCell(int2(id.xy));
	Label[id.xy] = crack > CrackLimit ? None : Index(int2(id.xy));
	Target[id.xy] = IsCrackRidge(int2(id.xy)) ? Index(int2(id.xy)) : None;
	Sums.Store3(Index(int2(id.xy)) * 12, uint3(0, 0, 0));
}

// lowest index wins inside a plate and a voronoi cell
[numthreads(8, 8, 1)] void Spread(uint3 id : SV_DispatchThreadID)
{
	uint label = Label[id.xy];
	if (label == None)
		return;
	const uint cell = Source[id.xy];
	[unroll] for (int i = 0; i < 4; i++)
	{
		const int2 side = Wrap(int2(id.xy) + Sides[i]);
		const uint other = Label[side];
		if (other < label && Source[side] == cell) {
			label = other;
		}
	}
	label = min(label, Label[Texel(label)]);
	Label[id.xy] = label;
}

// crack art texels join the shard next to them
[numthreads(8, 8, 1)] void Fill(uint3 id : SV_DispatchThreadID)
{
	if (Label[id.xy] != None)
		return;
	uint label = None;
	[unroll] for (int i = 0; i < 4; i++)
	{
		label = min(label, Label[Wrap(int2(id.xy) + Sides[i])]);
	}
	Label[id.xy] = label;
}

[numthreads(8, 8, 1)] void Sum(uint3 id : SV_DispatchThreadID)
{
	const uint label = Label[id.xy];
	if (label == None)
		return;
	const int2 offset = int2(Offset(float2(int2(id.xy) - Texel(label))));
	const uint address = label * 12;
	Sums.InterlockedAdd(address, asuint(offset.x));
	Sums.InterlockedAdd(address + 4, asuint(offset.y));
	Sums.InterlockedAdd(address + 8, 1);
}

// jump flood from every texel that touches another shard
[numthreads(8, 8, 1)] void FloodSeed(uint3 id : SV_DispatchThreadID)
{
	const uint label = Label[id.xy];
	bool edge = label == None;
	[unroll] for (int i = 0; i < 4; i++)
	{
		edge = edge || Label[Wrap(int2(id.xy) + Sides[i])] != label;
	}
	Source[id.xy] = edge ? Index(int2(id.xy)) : None;
}

[numthreads(8, 8, 1)] void Flood(uint3 id : SV_DispatchThreadID)
{
	uint best = None;
	float bestDistance = 1e9;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			const uint candidate = Source[Wrap(int2(id.xy) + int2(x, y) * int(Step))];
			if (candidate == None)
				continue;
			const float d = length(Offset(float2(Texel(candidate) - int2(id.xy))));
			if (d < bestDistance) {
				bestDistance = d;
				best = candidate;
			}
		}
	}
	Target[id.xy] = best;
}

// distance in units to the nearest crack centre line, that crack's strength from the art and the way to it
[numthreads(8, 8, 1)] void CrackDistance(uint3 id : SV_DispatchThreadID)
{
	const uint nearest = Source[id.xy];
	if (nearest == None) {
		Detail[uint3(id.xy, 3)] = float4(1e4, 0.0, 0.0, 0.0);
		return;
	}
	const float2 toCrack = Offset(float2(Texel(nearest) - int2(id.xy))) / TexelsPerUnit;
	Detail[uint3(id.xy, 3)] = float4(length(toCrack), CrackAlpha(Texel(nearest)), toCrack);
}

// offset to the shard centre in units, distance to its edge in units, shard random
[numthreads(8, 8, 1)] void Finish(uint3 id : SV_DispatchThreadID)
{
	const uint label = Label[id.xy];
	const uint nearest = Source[id.xy];
	if (label == None || nearest == None) {
		Detail[uint3(id.xy, 0)] = 0.0;
		return;
	}
	const uint3 sum = Sums.Load3(label * 12);
	const float2 middle = float2(Texel(label)) + float2(asint(sum.xy)) / float(sum.z);
	const float2 toCenter = Offset(middle - float2(id.xy)) / TexelsPerUnit;
	const float edge = length(Offset(float2(Texel(nearest) - int2(id.xy)))) / TexelsPerUnit;
	const float random = float(Random::pcg2d(uint2(label, 0x51A7)).x) / 4294967295.0;
	Detail[uint3(id.xy, 0)] = float4(toCenter, edge, random);
}

// wind drift field, the water shader stretches it along the wind
[numthreads(8, 8, 1)] void Snow(uint3 id : SV_DispatchThreadID)
{
	const float2 p = (float2(id.xy) + 0.5) * (float(DriftCells) / Size);
	const float warp = TileNoise(p * 3.0, DriftCells * 3);
	const float field = TileFbm(p + warp * 1.5, DriftCells);
	Detail[uint3(id.xy, 1)] = float4(field, warp, 0.0, 0.0);
}

// ice haze and the normal xy, so the water shader needs no slot for the game textures
[numthreads(8, 8, 1)] void Ice(uint3 id : SV_DispatchThreadID)
{
	const float haze = dot(IceTexture.Load(int3(Scaled(IceTexture, id.xy), 0)).rgb, float3(0.2126, 0.7152, 0.0722));
	const float2 normal = IceNormalTexture.Load(int3(Scaled(IceNormalTexture, id.xy), 0)).xy;
	Detail[uint3(id.xy, 2)] = float4(haze, 0.0, normal);
}
