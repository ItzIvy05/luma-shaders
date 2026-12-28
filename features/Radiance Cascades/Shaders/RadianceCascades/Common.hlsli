// Constants and helpers of the radiance cascades near layer, which works on a half-resolution grid ("work pixels").

#ifndef RC_COMMON_HLSLI
#define RC_COMMON_HLSLI

#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"

cbuffer RCPerPass : register(b1)
{
	float2 NDCToViewMul;
	float2 NDCToViewAdd;

	uint2 WorkSize;  // work pixels in use this frame (dynamic resolution applied)
	float2 RcpWorkSize;

	float2 FullUVScale;     // work uv -> uv in the full-resolution engine targets
	float2 RcpTextureSize;  // 1 / allocated size of the work-grid textures; WorkSize may cover only part of them

	uint2 FullSize;      // full-resolution pixels in use this frame
	uint2 ParentProbes;  // probe grid of cascade CascadeIndex + 1

	uint2 TileBits;  // log2 of the directions along x and y in a probe's tile
	uint2 ParentTileBits;

	uint2 SiblingBits;  // log2 of the texels along x and y the reader below averages in one fetch
	uint CascadeIndex;
	float InteriorFade;  // per game unit from the camera, see InteriorCover

	uint StepCount;       // samples per ray interval
	float IntervalStart;  // work pixels from the probe
	float StepGrowth;     // a step that starts at t ends at t * StepGrowth + StepLength
	float StepLength;

	float Thickness;  // assumed depth of surfaces, game units
	float Strength;
	float AOPower;
	float AORadius;  // distance past which a surface no longer darkens the AO, game units

	float2 ProbeJitter;   // this frame's offset of the cascade-0 probe grid, in work pixels
	float HistoryWeight;  // share of last frame kept in the resolve, 0 = none
	uint FrameIndex;

	uint3 FarDims;        // far layer cells per axis; the texture stacks six faces along z
	uint FarEnabled;      // 1 when the far layer was built this frame (exteriors with Skylighting)
	float FarBounce;      // albedo of the surfaces the far layer assumes around each cell
	float FarSky;         // weight of sky light in the far layer; 0 while the game's ambient is kept whole
	float AmbientAmount;  // share of the ambient's occlusion taken from the traced environment
	float AmbientBounce;  // share of the game's ambient term kept in the radiance; 1 leaves the lit scene as it is

	float InteriorCover;     // the interior layer carries saturate(InteriorCover - distance * InteriorFade) of a pixel's light; 0 without its grid
	float InteriorStrength;  // multiplier on interior-layer light
	float InteriorReach;     // indoors, distance past which the screen trace leaves light to the interior layer; 0 = no limit
	float MultiBounce;       // share of last frame's indirect light that bounces again; 0 without history

	uint EnvFlags;          // kEnvSkylighting, kEnvIBL: which environment inputs are bound
	uint DetailAO;          // 1 when the full-resolution traced AO (CORTAO) is bound for the upsample
	float DetailAOHistory;  // share of last frame's traced AO kept; 0 without usable history
	uint MeasureAlbedo;     // 1 when off-screen bounce takes the albedo measured on screen, 0 for FarBounce

	float2 TerrainHeightRange;  // world z of heightmap values 0 and 1
	uint TerrainBound;          // 1 when Terrain Shadows' heightmap is bound, so the far layer can skip cells under the ground
	uint AlbedoReset;           // 1 starts the measured albedo over

	float2 JitterShift;
};

static const float kSkyViewZ = 1e7;
static const float kFirstPersonDepth = 16.5;  // view depth below which a pixel is the first-person body or weapon; mirrors LightLimitFix::CONTACT_SHADOW_FIRST_PERSON_MAX_DEPTH
static const uint kEnvSkylighting = 1;
static const uint kEnvIBL = 2;
static const uint3 kSkyDims = uint3(256, 256, 128);                // Mirrors Skylighting::ARRAY_DIM.
static const float3 kSkyVolumeSize = 10000.0 * float3(1, 1, 0.5);  // Mirrors Skylighting::ARRAY_SIZE.
static const uint kProbeSpacing0 = 2;                              // Mirrors RadianceCascades::kProbeSpacing0.
static const float3 kLuminance = float3(0.2126, 0.7152, 0.0722);

SamplerState samplerPointClamp : register(s0);
SamplerState samplerLinearClamp : register(s1);

// Skylighting cells the far grid starts before the volume's edge, so far cells stay on world-aligned boundaries as the volume scrolls.
uint3 FarPhase() { return SharedData::skylightingSettings.ArrayOrigin.xyz & (kSkyDims / FarDims - 1); }

uint ProbeSpacing(uint cascade) { return kProbeSpacing0 << cascade; }

// Centre of probe p in work pixels; only cascade 0 jitters, a shift of the sparser grids reads as flicker.
float2 ProbeCentre(uint2 p, uint cascade)
{
	return (p + 0.5) * ProbeSpacing(cascade) + (cascade == 0 ? ProbeJitter : 0.0);
}

float3 WorkToViewPosition(float2 workPos, float viewZ)
{
	return float3((NDCToViewMul * (workPos * RcpWorkSize) + NDCToViewAdd) * viewZ, viewZ);
}

// Full-resolution pixel under the centre of work pixel p; integer maths, as the centre sits on a texel corner.
uint2 WorkToFullPixel(uint2 p)
{
	return min(((p * 2 + 1) * FullSize) / (WorkSize * 2), FullSize - 1);
}

// Relative change of 1 / view z per work pixel, which is linear across a plane on screen.
uint PackSlope(float2 slope) { return f32tof16(slope.x) | (f32tof16(slope.y) << 16); }
float2 UnpackSlope(uint packed) { return float2(f16tof32(packed), f16tof32(packed >> 16)); }

// Share of the light at view position P the interior layer carries, for the rest the game's ambient stays.
float InteriorShare(float3 P) { return saturate(InteriorCover - length(P) * InteriorFade); }

// How close Q lies to the plane through P, 1 on it; tolerance is a share of the view depth.
float PlaneWeight(float3 Q, float3 P, float3 N, float tolerance)
{
	return exp(-abs(dot(Q - P, N)) / max(P.z * tolerance, 1.0));
}

uint SpreadBits(uint v)
{
	v = (v | (v << 8)) & 0x00FF00FFu;
	v = (v | (v << 4)) & 0x0F0F0F0Fu;
	v = (v | (v << 2)) & 0x33333333u;
	return (v | (v << 1)) & 0x55555555u;
}

// Morton order: the directions of the cascade above that subdivide this one are neighbours in its tile.
uint DirectionIndex(uint2 local)
{
	return SpreadBits(local.x) | (SpreadBits(local.y) << 1);
}

float2 DirectionFromIndex(uint j, uint directionCount)
{
	float2 dir;
	sincos((j + 0.5) / directionCount * Math::TAU, dir.y, dir.x);
	return dir;
}

#endif
