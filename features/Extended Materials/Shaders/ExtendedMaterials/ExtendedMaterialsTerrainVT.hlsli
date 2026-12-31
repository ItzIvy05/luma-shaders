#ifndef EM_TERRAIN_VT_HLSLI
#define EM_TERRAIN_VT_HLSLI

#define EM_VT_MIPS 12
#define EM_VT_PAGE_TEXELS 128
#define EM_VT_BORDER 8
#define EM_VT_TILE 144
#define EM_VT_TILES 64
#define EM_VT_POOL_SIZE 9216
#define EM_VT_TEXEL0 0.125
#define EM_VT_MAX_ANISO 8.0

Texture2DArray<uint> TerrainVTPageTable : register(t23);
Texture2DArray<float4> TerrainVTPool : register(t105);
SamplerState TerrainVTSampler : register(s7);

namespace TerrainVT
{
	static const float BakeMipBias = -0.5;

#define EM_VT_ALBEDO_GAMMA 2.2

	float3 EncodeAlbedo(float3 working)
	{
#if defined(ENABLE_LL) || defined(TRUE_PBR)
		return pow(saturate(working), 1.0 / EM_VT_ALBEDO_GAMMA);
#else
		return saturate(working);
#endif
	}

	float3 DecodeAlbedo(float3 stored)
	{
#if defined(ENABLE_LL) || defined(TRUE_PBR)
		return pow(abs(stored), EM_VT_ALBEDO_GAMMA);
#else
		return stored;
#endif
	}

#define EM_VT_LEGACY_POWER_MIN (2.0 / 31.0)

	float EncodeSpecPower(float power)
	{
		return max(sqrt(saturate(power / 255.0)), EM_VT_LEGACY_POWER_MIN);
	}

	float PbrShare(float storedPower)
	{
		return saturate(1.0 - storedPower / EM_VT_LEGACY_POWER_MIN);
	}

	float EncodeHeight(float raw)
	{
		return saturate(raw * 0.5 + 0.5);
	}

	float DecodeHeight(float stored)
	{
		return stored * 2.0 - 1.0;
	}

	struct Result
	{
		bool hit;
		float4 albedo;
		float4 normalGloss;
		float4 rmaos;
	};

	float MipLevel(float2 dx, float2 dy)
	{
		const float lx = length(dx);
		const float ly = length(dy);
		const float footprint = max(max(lx, ly) / EM_VT_MAX_ANISO, min(lx, ly));
		return clamp(log2(max(footprint, 1e-6) / EM_VT_TEXEL0), 0.0, EM_VT_MIPS - 1.0);
	}

	float CoarserWeight(float level)
	{
		return saturate((frac(level) - 0.5) * 4.0 + 0.5);
	}

	bool Lookup(float2 worldXY, uint mip, out uint2 tile, out uint foundMip)
	{
		tile = 0;
		foundMip = mip;
		for (uint m = mip; m < EM_VT_MIPS; m++) {
			const int2 page = (int2)floor(worldXY / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m)));
			const uint entry = TerrainVTPageTable.Load(int4(page & 63, m, 0));
			const uint2 tag = uint2(entry >> 16, entry >> 23) & 0x7F;
			if ((entry >> 31) != 0 && all(tag == (uint2)((page >> 6) & 0x7F))) {
				tile = uint2(entry & 0xFF, (entry >> 8) & 0xFF);
				foundMip = m;
				return true;
			}
		}
		return false;
	}

	float2 PoolUV(float2 worldXY, uint2 tile, uint m)
	{
		const float side = EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << m);
		const float2 inPage = frac(worldXY / side);
		return (tile * EM_VT_TILE + EM_VT_BORDER + inPage * EM_VT_PAGE_TEXELS) / EM_VT_POOL_SIZE;
	}

	void PoolGradients(float2 dx, float2 dy, uint m, out float2 poolDX, out float2 poolDY)
	{
		const float toTexels = 1.0 / (EM_VT_TEXEL0 * (float)(1u << m));
		const float major = max(length(dx), length(dy)) * toTexels;
		const float scale = toTexels * min(1.0, EM_VT_MAX_ANISO / max(major, 1e-6)) / EM_VT_POOL_SIZE;
		poolDX = dx * scale;
		poolDY = dy * scale;
	}

	Result SampleMip(float2 worldXY, float2 dx, float2 dy, uint mip)
	{
		Result r;
		r.albedo = 0;
		r.normalGloss = 0;
		r.rmaos = 0;
		uint2 tile;
		uint m;
		r.hit = Lookup(worldXY, mip, tile, m);
		[branch] if (r.hit)
		{
			const float2 uv = PoolUV(worldXY, tile, m);
			float2 gx, gy;
			PoolGradients(dx, dy, m, gx, gy);
			r.albedo = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 0), gx, gy);
			r.normalGloss = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 1), gx, gy);
			r.rmaos = TerrainVTPool.SampleGrad(TerrainVTSampler, float3(uv, 2), gx, gy);
		}
		return r;
	}

	Result Sample(float2 worldXY, float2 dx, float2 dy)
	{
		const float level = MipLevel(dx, dy);
		const uint mip = (uint)level;
		const float w = CoarserWeight(level);
		Result r = SampleMip(worldXY, dx, dy, w < 1.0 ? mip : mip + 1);
		[branch] if (r.hit && w > 0.0 && w < 1.0)
		{
			const Result coarser = SampleMip(worldXY, dx, dy, mip + 1);
			if (coarser.hit) {
				r.albedo = lerp(r.albedo, coarser.albedo, w);
				r.normalGloss = lerp(r.normalGloss, coarser.normalGloss, w);
				r.rmaos = lerp(r.rmaos, coarser.rmaos, w);
			}
		}
		return r;
	}

	float LegacyPower(Result r)
	{
		const float stored = max(r.normalGloss.z, EM_VT_LEGACY_POWER_MIN);
		return stored * stored * 255.0;
	}

	void LegacySpecular(Result r, out float shininess, out float gloss)
	{
		const float roughness = clamp(r.rmaos.x, 0.05, 1.0);
		const float pbrShininess = 2.0 / (roughness * roughness * roughness * roughness) - 2.0;
		const float pbr = PbrShare(r.normalGloss.z);
		shininess = lerp(LegacyPower(r), pbrShininess, pbr);
		gloss = lerp(r.normalGloss.w, r.rmaos.w * (pbrShininess + 8.0) / 8.0, pbr);
	}

	float4 PbrRmaos(Result r)
	{
		const float4 legacy = float4(sqrt(sqrt(2.0 / (LegacyPower(r) + 2.0))), 0.0, 1.0, 0.04 * r.normalGloss.w);
		return lerp(legacy, r.rmaos, PbrShare(r.normalGloss.z));
	}

	struct HeightPage
	{
		int2 page;
		uint2 tile;
		uint mip;
		bool hit;
	};

	HeightPage NoHeightPage()
	{
		HeightPage p;
		p.page = int2(0x7FFFFFFF, 0x7FFFFFFF);
		p.tile = 0;
		p.mip = 0;
		p.hit = false;
		return p;
	}

	float SampleHeightAt(float2 worldXY, uint mip, inout HeightPage cached)
	{
		const int2 page = (int2)floor(worldXY / (EM_VT_PAGE_TEXELS * EM_VT_TEXEL0 * (float)(1u << mip)));
		[branch] if (any(page != cached.page))
		{
			cached.page = page;
			cached.hit = Lookup(worldXY, mip, cached.tile, cached.mip);
		}
		float stored = 0.5;
		[branch] if (cached.hit)
			stored = TerrainVTPool.SampleLevel(TerrainVTSampler, float3(PoolUV(worldXY, cached.tile, cached.mip), 3), 0).a;
		return DecodeHeight(stored);
	}
}

#endif
