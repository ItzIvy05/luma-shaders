// The voxel interior's surface colours: averageTexture averages one diffuse or glow texture, cells gives every cell its mesh's colour times its vertex colour.

#include "Common/ColorManagement.hlsli"
#include "RadianceCascades/Common.hlsli"
#include "RadianceCascades/Interior.hlsli"
#include "RadianceCascades/Voxels.hlsli"

Texture2D<float4> Diffuse : register(t0);
StructuredBuffer<uint> CellInstance : register(t1);  // instance + 1 of the mesh covering the cell, 0 none
StructuredBuffer<uint> CellTint : register(t2);      // averaged vertex colour, RGB9E5
StructuredBuffer<uint> InstanceTexture : register(t3);
StructuredBuffer<float4> TextureAlbedoIn : register(t4);

RWStructuredBuffer<float4> TextureAlbedo : register(u0);
RWStructuredBuffer<uint> CellAlbedo : register(u1);  // RGB9E5, 0 for no surface
RWStructuredBuffer<uint> CellInfo : register(u2);    // takes the cell's cutout opening

static const uint kAverageSamples = 16;  // per axis, for a texture without a small mip
static const uint kCoverageSize = 64;    // mip the alpha test share is read from

// Share of the texture the alpha test keeps (Lighting.hlsl discards below AlphaTestRef); 1 without a test.
float AlphaCoverage(uint levels)
{
	const uint ref = (TextureFlags >> 8) & 255u;
	if (ref == 0) {
		return 1.0;
	}
	uint width;
	uint height;
	uint count;
	uint mip = 0;
	Diffuse.GetDimensions(0, width, height, count);
	[loop] while (mip + 1 < levels && max(width, height) > kCoverageSize)
	{
		++mip;
		Diffuse.GetDimensions(mip, width, height, count);
	}
	const uint sx = min(width, kAverageSamples);
	const uint sy = min(height, kAverageSamples);
	uint kept = 0;
	[loop] for (uint y = 0; y < sy; ++y)
	{
		[loop] for (uint x = 0; x < sx; ++x)
		{
			kept += Diffuse.Load(int3(x * width / sx, y * height / sy, mip)).a * 255.0 >= (float)ref ? 1u : 0u;
		}
	}
	return kept / (float)(sx * sy);
}

[numthreads(1, 1, 1)] void averageTexture() {
	uint width;
	uint height;
	uint levels;
	Diffuse.GetDimensions(0, width, height, levels);
	uint count;
	Diffuse.GetDimensions(levels - 1, width, height, count);
	const uint sx = min(width, kAverageSamples);
	const uint sy = min(height, kAverageSamples);
	float3 sum = 0;
	[loop] for (uint y = 0; y < sy; ++y)
	{
		[loop] for (uint x = 0; x < sx; ++x)
			sum += Diffuse.Load(int3(x * width / sx, y * height / sy, levels - 1)).rgb;
	}
	const float3 average = sum / (sx * sy);
	const bool pbr = (TextureFlags & 1u) != 0;
	const bool glow = (TextureFlags & 2u) != 0;
	// as glowColor and baseColor in Lighting.hlsl
	float3 color = glow ? ColorManagement::TextureToWorking(average, pbr) * SharedData::linearLightingSettings.glowmapMult : Color::LambertAlbedo(ColorManagement::DiffuseToWorking(average, pbr));
	if (pbr)
		color = Color::LinearToPBRMaterial(color);
	TextureAlbedo[TextureIndex] = float4(color, glow ? 1.0 : AlphaCoverage(levels));
}

	[numthreads(64, 1, 1)] void cells(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
	const uint id = (gid.y * GroupsX + gid.x) * 64 + gi;
	if (id >= CellCount)
		return;
	const uint instance = CellInstance[id];
	if (instance == 0) {
		CellAlbedo[id] = 0;
		return;
	}
	const uint textureIndex = InstanceTexture[instance - 1];
	const float4 material = textureIndex == kNoTexture ? float4(Albedo.xxx, 1) : TextureAlbedoIn[textureIndex];
	CellAlbedo[id] = PackRadiance(max(material.rgb * UnpackRadiance(CellTint[id]), 1e-4));
	CellInfo[id] = (CellInfo[id] & 0x00FFFFFFu) | ((uint)round(saturate(1.0 - material.a) * 255.0) << 24);
}
