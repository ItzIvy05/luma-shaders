namespace IceCover
{
	// break map packs the minute a spot broke in the high 24 bits and the hit strength in the low 8
	Texture2D<uint> BreakMap : register(t75);
	// baked at load: slice 0 shard centre offset, edge distance and random, slice 1 snow drift field, slice 2 ice haze and normal xy, slice 3 distance to the crack centre lines, their strength and the way to them
	Texture2DArray<float4> DetailMap : register(t107);
	// rgb wind blown snow, alpha crack network
	Texture2D<float4> SnowCrackTexture : register(t104);
	// world height of every loaded land vertex, 128 units apart (IceCover::UpdateLand)
	Texture2D<float> LandHeights : register(t108);

	static const float LandSpacing = 128.0;
	static const float NoLand = -1.0e6;
	// fast reaches keep this much of the shelf, matches FastShelf in IceCover.cpp
	static const float FastShelf = 0.35;
	// shards along the shelf edge open between this fraction of the shelf and all of it, so the edge breaks along them
	static const float ShelfJitter = 0.7;
	// open shards this much deeper than the shelf can still show the cut face of the ice beside them
	static const float ShelfReach = 16.0;

	static const int MapSize = 512;
	static const float TexelSize = 16.0;
	static const float HeightTolerance = 64.0;
	static const float OpenFraction = 0.5;
	// past the last mip, so a sample returns the texture average
	static const float MeanLevel = 16.0;

	static const float3 BodyColor = float3(0.02, 0.035, 0.045);
	static const float3 SkinColor = float3(0.012, 0.02, 0.026);
	static const float3 SnowColor = float3(0.90, 0.94, 0.98);
	static const float3 FractureColor = float3(0.88, 0.94, 0.98);
	static const float3 WallColor = float3(0.10, 0.16, 0.18);
	static const float3 SubmergedColor = float3(0.03, 0.06, 0.07);

	static const float IceTileSize = 768.0;
	static const float SnowTileSize = 320.0;
	static const float OldCrackTileSize = 1400.0;
	static const float2 WindDirection = float2(0.6, 0.8);
	static const float2 DriftScale = float2(1.0 / 1100.0, 1.0 / 260.0);
	static const float DriftCells = 8.0;
	static const float DriftLimit = 0.57;
	static const float DriftContrast = 6.0;
	static const float DriftGrain = 3.0;
	static const float DriftEdge = 0.3;
	static const float DustLimit = 0.47;
	static const float DustGrain = 0.05;
	static const float DustAmount = 0.3;

	static const float IceF0 = 0.018;
	static const float IceRoughness = 0.04;
	static const float SnowRoughness = 0.7;
	static const float NormalStrength = 0.2;
	static const float SparkleStrength = 3.0;
	static const float GlintCell = 1.5;
	static const uint GlintSalt = 0x61A7;
	static const float GlintChance = 0.06;
	static const float MinGlint = 0.05;
	static const float MaxGlint = 0.12;

	static const float Thickness = 6.0;
	static const float Freeboard = 0.6;
	static const float SubmergedWall = 0.25;
	static const float OldCrackDepth = 3.0;
	static const float OldCrackStrength = 0.14;
	static const float BubbleDepth = 2.5;
	static const float BubbleCell = 2.5;
	static const float BubbleChance = 0.05;
	static const float BubbleStrength = 0.55;
	static const float DeepBubbleDepth = 5.0;
	static const float DeepBubbleCell = 4.0;
	static const uint DeepBubbleSalt = 0x3C91;
	static const float DeepBubbleChance = 0.05;
	static const float DeepBubbleStrength = 0.3;
	static const float StreakDepth = 4.0;
	static const float2 StreakScale = float2(1.0 / 700.0, 1.0 / 220.0);
	static const float StreakLimit = 0.08;
	static const float StreakSoftness = 0.1;
	static const float StreakStrength = 0.25;

	static const float ShardTileSize = 256.0;
	static const float ShardTexels = 1024.0;
	static const float NeighborStep = 0.5;
	// hits are stamped CrackSpread times wider than the hole (IceCover.cpp), so the hole only opens on the inner part
	static const float CrackSpread = 3.0;
	static const float MinShardThreshold = 1.0 - (1.0 - 0.15) / CrackSpread;
	static const float MaxShardThreshold = 1.0 - (1.0 - 0.55) / CrackSpread;
	static const float HitTilt = 0.08;
	static const float MinCrackWidth = 0.04;
	static const float MaxCrackWidth = 0.12;
	static const float CrackFade = 0.1;
	static const float CrackDepthFade = 0.6;
	// past ~76 degrees the reflection hides the inside of the sheet, flatter views only stretch the fracture planes
	static const float MaxCrackParallax = 4.0;
	static const float CrackBrightness = 0.6;
	static const float CrackOpacity = 0.75;

	static const float BrashSize = 6.0;
	static const float BrashChance = 0.45;
	static const float MinBrashGap = 0.08;
	static const float MaxBrashGap = 0.22;
	static const float BrashDrift = 1.2;
	static const float BrashSway = 0.8;
	static const float BrashBob = 0.12;
	static const float BrashOpacity = 0.9;

	struct Break
	{
		float strength;
		float age;
	};

	struct Surface
	{
		float alpha;
		float snow;
		float sparkle;
		float inner;
		float crack;
		float wall;
		float wallDepth;
		float floe;
		float skin;
		float2 tilt;
		float2 position;
	};

	struct Shard
	{
		float2 center;
		float2 toEdge;
		float edge;
		float seed;
	};

	int FindLake(float3 position)
	{
		[loop] for (uint i = 0; i < SharedData::iceCoverSettings.LakeCount; i++)
		{
			const float4 bounds = SharedData::iceCoverSettings.LakeBounds[i];
			const float height = SharedData::iceCoverSettings.LakeHeights[i >> 2][i & 3];
			if (all(position.xy >= bounds.xy) && all(position.xy <= bounds.zw) && abs(position.z - height) < HeightTolerance)
				return int(i);
		}
		return -1;
	}

	// terrain under the water, split into the same alternating triangles the engine builds land from (TES::GetLandHeight)
	float GetLandHeight(float2 position)
	{
		const float2 local = position / LandSpacing - float2(SharedData::iceCoverSettings.LandOrigin);
		const float2 corner = floor(local);
		const int2 texel = int2(corner);
		if (any(texel < 0) || any(texel >= int(SharedData::iceCoverSettings.LandSize) - 1))
			return NoLand;
		const float2 f = local - corner;
		const float h00 = LandHeights.Load(int3(texel, 0));
		const float h10 = LandHeights.Load(int3(texel + int2(1, 0), 0));
		const float h01 = LandHeights.Load(int3(texel + int2(0, 1), 0));
		const float h11 = LandHeights.Load(int3(texel + int2(1, 1), 0));
		if (((texel.x + texel.y) & 1) == 0) {
			if (f.x > f.y)
				return h00 + f.x * (h10 - h00) + f.y * (h11 - h10);
			return h00 + f.y * (h01 - h00) + f.x * (h11 - h01);
		}
		if (f.x + f.y <= 1.0)
			return h00 + f.x * (h10 - h00) + f.y * (h01 - h00);
		return h11 + (1.0 - f.x) * (h01 - h11) + (1.0 - f.y) * (h10 - h11);
	}

	// a shelf shard is open water once the bed under its centre is deeper than the shelf
	bool IsOpenShelf(float2 center, float seed, float height, float shelf)
	{
		return height - GetLandHeight(center) > shelf * lerp(ShelfJitter, 1.0, seed);
	}

	Break Decode(int2 texel)
	{
		Break result;
		result.strength = 0.0;
		result.age = 1.0;
		const int2 local = texel - SharedData::iceCoverSettings.Origin;
		if (any(local < 0) || any(local >= MapSize))
			return result;
		const uint packed = BreakMap.Load(int3(texel & (MapSize - 1), 0));
		if (packed == 0)
			return result;
		const float age = (SharedData::iceCoverSettings.Hours - float(packed >> 8) / 60.0) / SharedData::iceCoverSettings.RefreezeHours;
		if (age >= 1.0)
			return result;
		result.strength = float(packed & 0xFF) / 255.0;
		result.age = saturate(age);
		return result;
	}

	Break GetBreak(float2 position)
	{
		return Decode(int2(floor(position / TexelSize)));
	}

	// unhealed strength and the same faded by healing, blended between texels so holes do not follow the grid
	float2 SampleBreak(float2 position)
	{
		const float2 texel = position / TexelSize - 0.5;
		const float2 corner = floor(texel);
		const float2 weight = texel - corner;
		float4 strength;
		float4 fresh;
		[unroll] for (int i = 0; i < 4; i++)
		{
			const Break hit = Decode(int2(corner) + int2(i & 1, i >> 1));
			strength[i] = hit.strength;
			fresh[i] = hit.strength * (1.0 - hit.age);
		}
		const float2 top = lerp(float2(strength.x, fresh.x), float2(strength.y, fresh.y), weight.x);
		const float2 bottom = lerp(float2(strength.z, fresh.z), float2(strength.w, fresh.w), weight.x);
		return lerp(top, bottom, weight.y);
	}

	float3 CellSeed(int2 cell, uint salt)
	{
		return float3(Random::pcg3d(uint3(asuint(cell), salt))) / 4294967295.0;
	}

	float4 LoadShard(float2 position)
	{
		const int2 texel = int2(floor(position * (ShardTexels / ShardTileSize))) & (int(ShardTexels) - 1);
		return DetailMap.Load(int4(texel, 0, 0));
	}

	// the baked shard under this point, its edge distance filtered between texels so edges stay smooth
	Shard GetShard(float2 position, SamplerState wrapSampler)
	{
		const float2 local = position - floor(position / ShardTileSize) * ShardTileSize;
		const float4 edges = DetailMap.GatherBlue(wrapSampler, float3(local / ShardTileSize, 0.0));
		const float2 t = frac(local * (ShardTexels / ShardTileSize) - 0.5);
		Shard shard;
		shard.edge = lerp(lerp(edges.w, edges.z, t.x), lerp(edges.x, edges.y, t.x), t.y);
		const float2 slope = float2(lerp(edges.z - edges.w, edges.y - edges.x, t.y), lerp(edges.x - edges.w, edges.y - edges.z, t.x));
		shard.toEdge = -slope * rsqrt(max(dot(slope, slope), 1e-8));
		const float4 data = LoadShard(position);
		shard.center = position + data.xy;
		shard.seed = data.w;
		return shard;
	}

	// centre and random of the shard across the nearest edge
	float3 GetNeighbor(Shard shard, float2 position)
	{
		const float2 across = position + shard.toEdge * (shard.edge + NeighborStep);
		const float4 data = LoadShard(across);
		return float3(across + data.xy, data.w);
	}

	float Threshold(float seed)
	{
		return lerp(MinShardThreshold, MaxShardThreshold, seed);
	}

	// one random disc per cell, discs smaller than a pixel fade instead of turning into hard specks
	float Speck(float2 p, uint salt, float chance, float minRadius, float maxRadius, float aa)
	{
		const float2 cell = floor(p);
		const uint2 random = Random::pcg2d(asuint(int2(cell)) ^ salt);
		const float roll = float(random.x) / 4294967295.0;
		if (roll > chance)
			return 0.0;
		const float2 center = 0.25 + 0.5 * float2(random.y & 0xFFFF, random.y >> 16) / 65535.0;
		const float radius = lerp(minRadius, maxRadius, roll / chance);
		const float disc = 1.0 - smoothstep(radius - aa, radius + aa, length(p - cell - center));
		return disc * saturate(radius / aa);
	}

	// small broken pieces drifting with the wind and bobbing, slipping under the sheet at the hole edges
	float Brash(float2 position, float footprint, out float2 tilt)
	{
		const float time = SharedData::Timer;
		const float2 flow = WindDirection * (BrashDrift * time) + float2(sin(time * 0.7), cos(time * 0.53)) * BrashSway;
		const float2 p = (position - flow) / BrashSize;
		const float2 base = floor(p);
		const float2 f = p - base;
		float nearest = 1e9;
		float second = 1e9;
		float3 seed = 0.0;
		[unroll] for (int y = -1; y <= 1; y++)
		{
			[unroll] for (int x = -1; x <= 1; x++)
			{
				const float3 cellSeed = CellSeed(int2(base) + int2(x, y), 0xB2A5);
				const float2 offset = float2(x, y) + cellSeed.xy - f;
				const float distanceSq = dot(offset, offset);
				if (distanceSq < nearest) {
					second = nearest;
					nearest = distanceSq;
					seed = cellSeed;
				} else if (distanceSq < second) {
					second = distanceSq;
				}
			}
		}
		tilt = (seed.xy - 0.5) * (2.0 * BrashBob) * sin(time * 1.7 + seed.z * 6.283);
		if (seed.z > BrashChance)
			return 0.0;
		const float edge = 0.5 * (sqrt(second) - sqrt(nearest));
		const float gap = lerp(MinBrashGap, MaxBrashGap, frac(seed.z * 13.0));
		const float aa = max(footprint / BrashSize, 1e-3);
		return smoothstep(gap, gap + aa, edge);
	}

	// cut face of the sheet seen through a hole: a crisp lip above the waterline, a faint shadow below it
	void AddWall(inout Surface surface, float gap, float2 toWall, float2 parallax)
	{
		const float approach = dot(parallax, toWall);
		if (approach <= 1e-3)
			return;
		const float depth = gap / max(approach, 1e-3);
		if (depth >= Thickness)
			return;
		if (depth < Freeboard) {
			surface.wall = 1.0;
		} else {
			surface.wall = SubmergedWall * (1.0 - (depth - Freeboard) / (Thickness - Freeboard));
		}
		surface.wallDepth = depth / Thickness;
	}

	// a fresh fracture is one vertical plane through the sheet, the view ray meets it between the top and bottom of the ice
	float GetCrack(float2 position, float2 parallax, float reach, float aa, SamplerState wrapSampler)
	{
		const float4 trace = DetailMap.Sample(wrapSampler, float3(position / ShardTileSize, 3.0));
		const float2 view = parallax * min(1.0, MaxCrackParallax * rsqrt(max(dot(parallax, parallax), 1e-8)));
		const float toward = dot(view, trace.zw) / max(length(trace.zw), 1e-4);
		const float sink = Thickness * max(toward, 0.0);
		const float width = lerp(MinCrackWidth, MaxCrackWidth, trace.y);
		const float left = max(trace.x - sink, 0.0);
		const float depth = saturate(max(trace.x - width, 0.0) / max(sink, 1e-4));
		const float shown = saturate((trace.y - (1.0 - reach)) / CrackFade);
		return (1.0 - smoothstep(width, width + aa, left)) * saturate(2.0 * width / aa) * shown * (1.0 - depth * CrackDepthFade);
	}

	// flow is the flowmap alpha, how fast the river runs here, zero on still water
	Surface GetSurface(float3 positionMS, float3 viewDirection, float flow, SamplerState wrapSampler)
	{
		Surface surface = (Surface)0;
		if (SharedData::iceCoverSettings.LakeCount == 0)
			return surface;
		const float3 position = positionMS + FrameBuffer::CameraPosAdjust.xyz;
		const int lake = FindLake(position);
		if (lake < 0)
			return surface;
		surface.position = position.xy;
		const float footprint = length(fwidth(position.xy));
		const float2 parallax = viewDirection.xy / max(-viewDirection.z, 0.05);

		// river ice grows out from the banks over shallow water and breaks off along the shards at its edge
		const float shelf = SharedData::iceCoverSettings.LakeShelves[lake >> 2][lake & 3] * lerp(1.0, FastShelf, saturate(flow));
		[branch] if (shelf >= 0.0)
		{
			const float height = SharedData::iceCoverSettings.LakeHeights[lake >> 2][lake & 3];
			if (height - GetLandHeight(position.xy) > shelf + ShelfReach)
				return surface;
			const Shard edgeShard = GetShard(position.xy, wrapSampler);
			[branch] if (IsOpenShelf(edgeShard.center, edgeShard.seed, height, shelf))
			{
				const float3 neighbor = GetNeighbor(edgeShard, position.xy);
				if (!IsOpenShelf(neighbor.xy, neighbor.z, height, shelf)) {
					AddWall(surface, edgeShard.edge, edgeShard.toEdge, parallax);
				}
				surface.alpha = surface.wall;
				return surface;
			}
		}

		// wind packs the snow into long drifts, the snow grain cuts their edges and leaves patchy dust between them
		const float2 across = float2(-WindDirection.y, WindDirection.x);
		const float2 wind = float2(dot(position.xy, WindDirection), dot(position.xy, across));
		const float snowDetail = Color::RGBToLuminance(SnowCrackTexture.Sample(wrapSampler, position.xy / SnowTileSize).rgb);
		const float grain = snowDetail - Color::RGBToLuminance(SnowCrackTexture.SampleLevel(wrapSampler, float2(0.0, 0.0), MeanLevel).rgb);
		const float field = DetailMap.Sample(wrapSampler, float3(wind * DriftScale / DriftCells, 1.0)).x;
		const float drift = saturate(((field - DriftLimit) * DriftContrast + grain * DriftGrain) / DriftEdge + 0.5);
		const float dust = smoothstep(DustGrain, DustGrain + 0.15, grain) * smoothstep(DustLimit, DriftLimit, field) * DustAmount;
		surface.snow = max(drift, dust);
		[branch] if (surface.snow > 0.0)
		{
			surface.sparkle = Speck(position.xy / GlintCell, GlintSalt, GlintChance, MinGlint, MaxGlint, max(footprint / GlintCell, 1e-4)) * saturate(1.0 - footprint / 2.5) * surface.snow;
		}

		// old frozen cracks, air streaks and two layers of trapped bubbles sit inside the sheet
		const float oldCrack = SnowCrackTexture.Sample(wrapSampler, (position.xy + parallax * OldCrackDepth) / OldCrackTileSize).a;
		const float2 deep = position.xy + parallax * StreakDepth;
		const float haze = DetailMap.Sample(wrapSampler, float3(float2(dot(deep, WindDirection), dot(deep, across)) * StreakScale, 2.0)).x - DetailMap.SampleLevel(wrapSampler, float3(0.0, 0.0, 2.0), MeanLevel).x;
		const float streak = smoothstep(StreakLimit, StreakLimit + StreakSoftness, haze);
		const float bubbles = Speck((position.xy + parallax * BubbleDepth) / BubbleCell, 0, BubbleChance, 0.06, 0.2, max(footprint / BubbleCell, 1e-4));
		const float deepBubbles = Speck((position.xy + parallax * DeepBubbleDepth) / DeepBubbleCell, DeepBubbleSalt, DeepBubbleChance, 0.05, 0.16, max(footprint / DeepBubbleCell, 1e-4));
		surface.inner = saturate(smoothstep(0.6, 0.95, oldCrack) * OldCrackStrength + streak * StreakStrength + bubbles * BubbleStrength + deepBubbles * DeepBubbleStrength) * (1.0 - surface.snow);
		surface.alpha = lerp(SharedData::iceCoverSettings.Opacity, 1.0, max(surface.snow, surface.inner));

		// everything below only runs near a break
		const float2 here = SampleBreak(position.xy);
		[branch] if (here.x <= 0.0)
			return surface;

		const Shard shard = GetShard(position.xy, wrapSampler);
		const float own = SampleBreak(shard.center).x;

		[branch] if (own > Threshold(shard.seed))
		{
			const Break centerHit = GetBreak(shard.center);
			if (centerHit.strength > 0.0) {
				surface.skin = saturate((centerHit.age - OpenFraction) / (1.0 - OpenFraction));
			}
			surface.snow = 0.0;
			surface.inner = 0.0;
			surface.sparkle = 0.0;
			float2 tilt;
			surface.floe = Brash(position.xy, footprint, tilt);
			[branch] if (surface.floe > 0.0)
			{
				surface.tilt = tilt;
				surface.alpha = BrashOpacity * surface.floe;
				return surface;
			}
			surface.alpha = surface.skin * SharedData::iceCoverSettings.Opacity;
			const float3 neighbor = GetNeighbor(shard, position.xy);
			if (SampleBreak(neighbor.xy).x <= Threshold(neighbor.z)) {
				AddWall(surface, shard.edge, shard.toEdge, parallax);
			}
			surface.alpha = max(surface.alpha, surface.wall);
			return surface;
		}

		// fresh fractures follow the crack art around a hole and heal as it refreezes
		const float reach = saturate(here.y * 2.0);
		surface.crack = GetCrack(position.xy, parallax, reach, max(footprint, 1e-3), wrapSampler) * (1.0 - surface.snow * 0.7);
		surface.tilt = (frac(shard.seed * float2(97.31, 61.73)) - 0.5) * (2.0 * HitTilt) * reach;
		surface.alpha = max(surface.alpha, surface.crack * CrackOpacity);
		return surface;
	}

	void Apply(float3 positionMS, float3 viewDirection, float3 reflection, float dirShadow, float flow, SamplerState wrapSampler, inout float3 color, inout float opacity)
	{
		const Surface surface = GetSurface(positionMS, viewDirection, flow, wrapSampler);
		[branch] if (surface.alpha <= 0.0)
			return;

		const float4 iceDetail = DetailMap.Sample(wrapSampler, float3(surface.position / IceTileSize, 2.0));
		const float haze = iceDetail.x;
		const float3 snowTexture = SnowCrackTexture.Sample(wrapSampler, surface.position / SnowTileSize).rgb;
		const float3 fracture = ColorManagement::SRGBToWorking(FractureColor);

		float3 albedo = ColorManagement::SRGBToWorking(BodyColor) * lerp(0.9, 1.1, haze);
		albedo = lerp(albedo, ColorManagement::SRGBToWorking(SkinColor), surface.skin);
		albedo = lerp(albedo, fracture, surface.inner);
		albedo = lerp(albedo, fracture * CrackBrightness, surface.crack);
		// wet broken pieces are a little lighter and frosted where they shattered
		albedo = lerp(albedo, fracture * 0.45, surface.floe * 0.5);
		albedo = lerp(albedo, ColorManagement::SRGBToWorking(SnowColor) * (snowTexture / max(Color::RGBToLuminance(snowTexture), 1e-3)) * lerp(0.85, 1.05, Color::RGBToLuminance(snowTexture)), surface.snow);
		const float3 wall = lerp(ColorManagement::SRGBToWorking(WallColor), ColorManagement::SRGBToWorking(SubmergedColor), saturate(surface.wallDepth * 4.0));
		albedo = lerp(albedo, wall, saturate(surface.wall * 4.0));

		const float roughness = lerp(lerp(IceRoughness, 0.2, haze * 0.3 + surface.crack * 0.5), SnowRoughness, surface.snow);
		const float2 normalTS = iceDetail.zw * 2.0 - 1.0;
		const float3 normal = normalize(float3(normalTS * NormalStrength * (1.0 - surface.skin) + surface.tilt, 1.0));
		const float3 lightDirection = SharedData::DirLightDirection.xyz;
		const float3 halfVector = normalize(lightDirection - viewDirection);
		const float3 sun = ShadowSampling::GetDirectionalLighting() * dirShadow;
		const float3 ambient = ShadowSampling::GetAmbientLighting(positionMS);
		const float NdotL = saturate(dot(normal, lightDirection));
		const float NdotV = max(dot(normal, -viewDirection), 1e-2);
		const float NdotH = saturate(dot(normal, halfVector));
		const float fresnel = IceF0 + (1.0 - IceF0) * pow(1.0 - NdotV, 5.0);
		const float sunFresnel = IceF0 + (1.0 - IceF0) * pow(1.0 - saturate(dot(halfVector, -viewDirection)), 5.0);

		// the cut face is lit from the side and mostly by the sky
		const float3 diffuse = albedo * (sun * lerp(NdotL, 0.35, surface.wall) + ambient);
		const float topSurface = 1.0 - saturate(surface.wall * 4.0);
		const float3 specular = (reflection * fresnel * (1.0 - surface.snow * 0.85) + sun * step(1e-4, NdotL) * Math::PI * BRDF::D_GGX(roughness, NdotH) * sunFresnel / (4.0 * NdotV)) * topSurface;
		const float3 sparkle = sun * NdotL * surface.sparkle * SparkleStrength;
		const float3 ice = diffuse + specular + sparkle;

		// the water composite lerps from refraction by opacity, so fold the ice into both
		const float covered = opacity + surface.alpha * (1.0 - opacity);
		color = (color * (opacity * (1.0 - surface.alpha)) + ice * surface.alpha) / covered;
		opacity = covered;
	}

	// seen from below the sheet only blocks light
	float3 ApplyUnderwater(float3 positionMS, float flow, SamplerState wrapSampler, float3 color)
	{
		return color * (1.0 - GetSurface(positionMS, float3(0.0, 0.0, -1.0), flow, wrapSampler).alpha);
	}
}
