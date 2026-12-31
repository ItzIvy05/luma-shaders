// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-GPL-3.0-with-Modding-Exception

#include "Common/ColorManagement.hlsli"
#include "Common/Math.hlsli"

#if defined(PSHADER) || defined(CSHADER) || defined(COMPUTESHADER)
namespace AtmosphericOptics
{
	static const float Deg = Math::PI / 180.0;

	static const float AureoleIntensity = 0.3;
	static const float HaloIntensity = 1.25;
	static const float HaloInnerDarkening = 0.15;
	static const float TangentArcIntensity = 0.35;
	static const float TangentWingIntensity = 1.5;
	static const float SunDogIntensity = 32.0;
	static const float SunDogWobbleMin = 0.3;
	static const float SunDogWobbleMax = 1.2;
	static const float SunDogTallShare = 0.25;
	static const float SunDogTallMin = 1.5;
	static const float SunDogTallMax = 3.0;
	static const float MoonDogTallScale = 0.6;
	static const float SunDogGlowIntensity = 2.2;
	static const float SunDogGlowMin = 2.0;
	static const float SunDogGlowMax = 3.0;
	static const float SunDogAsymmetry = 0.25;
	static const float Parhelia120Intensity = 0.25;
	static const float SunDogDriftSpeed = 0.002;
	static const float SunDogFadeEnd = 58.0 * Deg;
	static const float SunDogReach = 20.0 * Deg;
	static const float CzaIntensity = 0.45;
	static const float ParhelicIntensity = 0.2;
	static const float ParhelicReach = 100.0;
	static const float PillarIntensity = 2.2;
	static const float MoonPillarGain = 2.0;
	static const float PillarFadeStart = 16.0 * Deg;
	static const float PillarFadeEnd = 36.0 * Deg;
	static const float SparkleIntensity = 4.0;
	static const float SparkleDensity = 700.0;
	static const float Patchiness = 0.4;
	static const float MasserHaloScale = 1.0;
	static const float SecundaHaloScale = 0.7;
	static const float MoonLightShare = 0.6;
	static const float MoonBlurRadius = 0.5 * Deg;
	static const float MoonColorShare = 0.12;
	static const float CoronaIntensity = 2.0;
	static const float CoronaSaturation = 1.3;
	static const float VanillaMoonGain = 4.0;

	static const float HaloSaturation = 2.3;
	static const float HaloTopSaturation = 0.45;
	static const float SunDogSaturation = 1.8;
	static const float CzaSaturation = 1.0;

	static const float RealSunRadius = 0.2666 * Deg;
	static const float SkySunRadius = 0.53 * Deg;
	static const float SkyMasserRadius = 8.0 * Deg;
	static const float SkySecundaRadius = 4.0 * Deg;
	static const float3 IceIndex = float3(1.3072, 1.3104, 1.3164);

	static const uint SpectrumSamples = 7;
	static const float SpectrumIndex[7] = { 1.3195, 1.3170, 1.3133, 1.3110, 1.3098, 1.3082, 1.3070 };
	static const float3 SpectrumSum = float3(3.65, 3.05, 2.6);
	static const float3 SpectrumColor[7] = {
		float3(0.35, 0.0, 1.0) / SpectrumSum,
		float3(0.0, 0.1, 1.0) / SpectrumSum,
		float3(0.0, 0.8, 0.6) / SpectrumSum,
		float3(0.3, 1.0, 0.0) / SpectrumSum,
		float3(1.0, 0.8, 0.0) / SpectrumSum,
		float3(1.0, 0.35, 0.0) / SpectrumSum,
		float3(1.0, 0.0, 0.0) / SpectrumSum
	};
	static const float3 Luma = float3(0.2126, 0.7152, 0.0722);

	static const float NearLightCos = 0.766;
	static const float ZenithViewSin = 0.766;
	static const float CzaMaxSunSin = 0.537;

	struct Display
	{
		float ring;
		float plates;
		float columns;
		float parhelic;
		float washout;
		float wobble;
	};

	float Sq(float x) { return x * x; }
	float3 Sq(float3 x) { return x * x; }

	float3 Saturate(float3 c, float s) { return lerp(dot(c, Luma).xxx, c, s); }

	float3 LightToLinearSRGB(float3 color)
	{
		color = ColorManagement::SceneToLinear(max(color, 0.0));
#	if defined(ENABLE_ACESCG)
		color = AP1TosRGB(color);
#	endif
		return max(color, 0.0);
	}

	float3 LightTint(float3 color, float share)
	{
		color = LightToLinearSRGB(color);
		const float luma = dot(color, Luma);
		return lerp(1.0, luma > 1e-6 ? color / luma : 1.0, share);
	}

	float MinDeviation(float n, float prismAngle)
	{
		return 2.0 * asin(saturate(n * sin(0.5 * prismAngle))) - prismAngle;
	}

	float3 MinDeviation(float3 n, float prismAngle)
	{
		return 2.0 * asin(saturate(n * sin(0.5 * prismAngle))) - prismAngle;
	}

	float RingProfile(float x, float edge, float edgeWidth, float coreTail, float softTail, float softShare)
	{
		float d = x - edge;
		float rise = saturate(d / edgeWidth + 0.5);
		rise = rise * rise * (3.0 - 2.0 * rise);
		float o = max(d, 0.0);
		return rise * lerp(exp(-o / coreTail), exp(-o / softTail), softShare);
	}

	float3 HaloSpectrum(float theta, float prismAngle, float edgeWidth, float coreTail, float softTail)
	{
		float3 result = 0.0;
		[unroll] for (uint i = 0; i < SpectrumSamples; i++)
		{
			result += SpectrumColor[i] * RingProfile(theta, MinDeviation(SpectrumIndex[i], prismAngle), edgeWidth, coreTail, softTail, 0.06);
		}
		return result;
	}

	float SunDogAzimuth(float n, float sinH, float cosH)
	{
		float nEff = sqrt(max(Sq(n) - sinH * sinH, 0.0)) / cosH;
		return 2.0 * asin(saturate(0.5 * nEff)) - 60.0 * Deg;
	}

	float3 SunDogSpectrum(float azimuth, float sinH, float cosH, float edgeWidth, float coreTail)
	{
		float redAz = SunDogAzimuth(SpectrumIndex[6], sinH, cosH);
		float violetAz = SunDogAzimuth(SpectrumIndex[0], sinH, cosH);
		float3 result = 0.0;
		[unroll] for (uint i = 0; i < SpectrumSamples; i++)
		{
			float t = (SpectrumIndex[i] - SpectrumIndex[6]) / (SpectrumIndex[0] - SpectrumIndex[6]);
			float dogAz = lerp(redAz, violetAz, t);
			result += SpectrumColor[i] * RingProfile(azimuth * cosH, dogAz * cosH, edgeWidth, coreTail, 3.0 * coreTail, 0.08);
		}
		return result;
	}

	float3 CzaSpectrum(float viewElev, float cosH, float width)
	{
		float3 arg = Sq(IceIndex) - cosH * cosH;
		float3 arcElev = asin(sqrt(saturate(arg)));
		return (arg <= 1.0 ? 1.0 : 0.0) * exp(-Sq((viewElev - arcElev) / width));
	}

	float3 TangentSpectrum(float dist, float edgeWidth)
	{
		float3 result = 0.0;
		[unroll] for (uint i = 0; i < SpectrumSamples; i++)
		{
			result += SpectrumColor[i] * RingProfile(dist, MinDeviation(SpectrumIndex[i], 60.0 * Deg), edgeWidth, 0.6 * Deg, 2.5 * Deg, 0.2);
		}
		return result;
	}

	float Hash(float3 p)
	{
		p = frac(p * 0.3183099 + 0.1);
		p *= 17.0;
		return frac(p.x * p.y * p.z * (p.x + p.y + p.z));
	}

	float TimeNoise(float t, float seed)
	{
		float i = floor(t);
		float f = frac(t);
		float a = frac(sin(i * 127.1 + seed * 311.7) * 43758.5453);
		float b = frac(sin((i + 1.0) * 127.1 + seed * 311.7) * 43758.5453);
		return lerp(a, b, f * f * (3.0 - 2.0 * f));
	}

	float ValueNoise(float3 p)
	{
		float3 i = floor(p);
		float3 f = frac(p);
		f = f * f * (3.0 - 2.0 * f);
		return lerp(lerp(lerp(Hash(i), Hash(i + float3(1, 0, 0)), f.x), lerp(Hash(i + float3(0, 1, 0)), Hash(i + float3(1, 1, 0)), f.x), f.y), lerp(lerp(Hash(i + float3(0, 0, 1)), Hash(i + float3(1, 0, 1)), f.x), lerp(Hash(i + float3(0, 1, 1)), Hash(i + float3(1, 1, 1)), f.x), f.y), f.z);
	}

	float Patches(float3 dir, float time)
	{
		float3 s = float3(dir.x * 2.2 + dir.y * 0.7, dir.y * 8.0 - dir.x * 2.5, dir.z * 8.0);
		float3 p = s + float3(time * 0.006, time * 0.002, 0.0);
		float n = ValueNoise(p * 1.6);
		return lerp(1.0, smoothstep(0.25, 0.75, n), Patchiness);
	}

	float Sparkles(float3 viewDir, float theta, float time)
	{
		float3 p = viewDir * SparkleDensity;
		float3 cell = floor(p);
		float seed = Hash(cell);
		[branch] if (seed < 0.993) return 0.0;
		float3 offset = p - cell - (0.3 + 0.4 * frac(seed * float3(13.1, 7.7, 3.3)));
		float glint = exp(-dot(offset, offset) * 30.0);
		float twinkle = smoothstep(0.6, 1.0, Hash(cell + floor(time * 4.0 + seed * 10.0)));
		return glint * twinkle * exp(-theta / (25.0 * Deg));
	}

	Display GetDisplay()
	{
		const float4 crystals = SharedData::atmosphericOpticsSettings.Crystals;
		const float4 look = SharedData::atmosphericOpticsSettings.Look;
		Display d;
		d.ring = crystals.x;
		d.plates = crystals.y;
		d.columns = crystals.z;
		d.parhelic = crystals.w;
		d.washout = look.x;
		d.wobble = look.y;
		return d;
	}

	bool Enabled() { return SharedData::atmosphericOpticsSettings.Enabled != 0; }

	float4 Render(float3 viewDir, float3 lightDir, float3 lightColor, float sunRadius, float time, bool moon = false, float discRadius = 0.0)
	{
		[branch] if (SharedData::atmosphericOpticsSettings.Look.z <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);
		lightDir = normalize(lightDir);
		const float cosTheta = dot(viewDir, lightDir);
		bool nearLight = cosTheta > NearLightCos;
		bool onParhelic = !moon && abs(viewDir.z - lightDir.z) < 4.0 * Deg;
		bool nearZenith = viewDir.z > ZenithViewSin && lightDir.z < CzaMaxSunSin;
		[branch] if (lightDir.z < -0.1045 || !(nearLight || onParhelic || nearZenith)) return float4(0.0, 0.0, 0.0, 1.0);
		float lightElev = asin(clamp(lightDir.z, -1.0, 1.0));
		float viewElev = asin(clamp(viewDir.z, -1.0, 1.0));
		float theta = acos(clamp(cosTheta, -1.0, 1.0));

		Display show = GetDisplay();
		const float colorShare = moon ? MoonColorShare : 1.0;
		if (moon) {
			show.columns = 0.0;
			show.parhelic = 0.0;
			show.plates *= lerp(0.2, 1.0, smoothstep(0.3, 0.8, show.plates - 0.5 * show.ring));
		}
		sunRadius = clamp(sunRadius, 0.05 * Deg, 5.0 * Deg);
		float discBlur = sunRadius * (1.0 + 2.0 * show.washout);
		float discScale = sunRadius / RealSunRadius;
		float colorLoss = saturate(1.0 / (1.0 + 0.15 * (discScale - 1.0))) * (1.0 - 0.75 * show.washout) * colorShare;
		float2 vh = viewDir.xy;
		float2 lh = lightDir.xy;
		float az = atan2(vh.x * lh.y - vh.y * lh.x, dot(vh, lh));
		float absAz = abs(az);
		float dy = viewElev - lightElev;
		float cosH = cos(lightElev);
		float sinH = sin(lightElev);
		float daylight = smoothstep(-1.0 * Deg, 2.0 * Deg, lightElev);

		float3 color = 0.0;
		[branch] if (theta < 40.0 * Deg)
			color = AureoleIntensity * daylight * (0.7 * exp(-theta / (2.5 * Deg)) + 0.3 * exp(-theta / (10.0 * Deg)));
		float darken = 0.0;

		[branch] if (theta < 36.0 * Deg && daylight > 0.0)
		{
			float3 d22 = MinDeviation(IceIndex, 60.0 * Deg);
			float ringEdge = sqrt(Sq(0.3 * Deg) + Sq(discBlur));
			float3 ring = RingProfile(theta, d22.g, ringEdge, max(0.25 * Deg, discBlur), 3.5 * Deg, 0.06).xxx;
			const float spectrumFade = smoothstep(d22.r + 2.5 * Deg, d22.r + 1.5 * Deg, theta);
			[branch] if (spectrumFade > 0.0)
				ring = lerp(ring, HaloSpectrum(theta, 60.0 * Deg, ringEdge, max(0.25 * Deg, discBlur), 3.5 * Deg), spectrumFade);

			float up = dy / max(theta, 1e-3);
			float lowSun = 1.0 - smoothstep(15.0 * Deg, 45.0 * Deg, lightElev);
			float sides = lerp(1.0, lerp(0.5, 1.0, 1.0 - up * up), show.plates * lowSun);
			float tangent = TangentArcIntensity * show.columns * lowSun * (pow(saturate(up), 6.0) + 0.5 * pow(saturate(-up), 6.0));

			float ringSat = HaloSaturation * lerp(1.0, HaloTopSaturation, smoothstep(0.3, 0.9, abs(up)));
			color += max(Saturate(HaloIntensity * show.ring * sides * (1.0 + tangent) * ring, ringSat * colorLoss), 0.0);
			float inside = 1.0 - smoothstep(d22.r - ringEdge, d22.r, theta);
			darken = HaloInnerDarkening * saturate(show.ring + 0.2) * inside * smoothstep(3.0 * Deg, 10.0 * Deg, theta) * daylight;
		}

		[branch] if (show.columns > 0.0 && lightElev < 45.0 * Deg && theta < 40.0 * Deg && abs(dy) > 5.0 * Deg && daylight > 0.0)
		{
			float x = az * cos(viewElev);
			float bend = lerp(0.9, -0.6, smoothstep(5.0 * Deg, 35.0 * Deg, lightElev));
			float dist = abs(dy) - bend * pow(abs(x), 1.4) * sign(dy);
			float lowerArc = 0.3 * step(0.0, viewElev) * smoothstep(15.0 * Deg, 30.0 * Deg, lightElev);
			float lower = dy < 0.0 ? lowerArc : 1.0;
			float reach = lerp(22.0, 12.0, smoothstep(10.0 * Deg, 35.0 * Deg, lightElev)) * Deg;
			float wing = exp(-Sq(x / reach)) * (1.0 - smoothstep(32.0 * Deg, 40.0 * Deg, theta));
			float wingSat = HaloSaturation * lerp(1.0, 0.3, smoothstep(4.0 * Deg, 14.0 * Deg, abs(x)));
			float3 arc = TangentSpectrum(dist, sqrt(Sq(0.35 * Deg) + Sq(discBlur)));
			color += max(Saturate(TangentWingIntensity * show.columns * wing * lower * arc, wingSat * colorLoss), 0.0);
		}

		[branch] if (abs(dy) < 10.0 * Deg && lightElev < SunDogFadeEnd && daylight > 0.0 && absAz < SunDogAzimuth(SpectrumIndex[0], sinH, cosH) + SunDogReach)
		{
			float side = az >= 0.0 ? 1.0 : -1.0;
			float vary = TimeNoise(time * SunDogDriftSpeed, side * 5.3 + 1.7);
			float tilt = saturate(show.wobble + 0.3 * (vary - 0.5));
			float wobble = lerp(SunDogWobbleMin, SunDogWobbleMax, tilt) * Deg;
			float glowLength = lerp(SunDogGlowMin, SunDogGlowMax, vary) * Deg;
			float sideGain = lerp(1.0 - SunDogAsymmetry, 1.0, vary);

			float spread = sqrt(Sq(wobble + lightElev * 0.04) + Sq(sunRadius));
			float fade = 1.0 - smoothstep(30.0 * Deg, SunDogFadeEnd, lightElev);
			float energy = (0.9 * Deg) / spread;
			float gain = show.plates * sideGain * sqrt(saturate(energy)) * fade;

			float dogEdge = sqrt(Sq(0.15 * Deg + 0.03 * wobble) + Sq(0.5 * discBlur));
			float coreTail = max(0.18 * Deg, 0.4 * discBlur) + 0.05 * wobble;
			float3 dog = SunDogSpectrum(absAz, sinH, cosH, dogEdge, coreTail);
			color += max(Saturate(SunDogIntensity * gain * exp(-Sq(dy / spread)) * dog, SunDogSaturation * colorLoss), 0.0);

			float tallLen = lerp(SunDogTallMin, SunDogTallMax, tilt) * Deg;
			float tallShare = SunDogTallShare * lerp(0.5, 1.0, tilt) * (moon ? MoonDogTallScale : 1.0);
			float tall = tallShare * exp(-Sq(dy / tallLen)) * (1.0 - smoothstep(6.0 * Deg, 9.0 * Deg, abs(dy)));
			color += max(Saturate(SunDogIntensity * gain * tall * dog, 0.6 * SunDogSaturation * colorLoss), 0.0);

			float dogAz = SunDogAzimuth(SpectrumIndex[3], sinH, cosH);
			float past = (absAz - dogAz) * cosH;
			float along = smoothstep(-0.5 * Deg, 1.0 * Deg, past) * exp(-max(past, 0.0) / glowLength);
			color += SunDogGlowIntensity * gain * along * exp(-Sq(dy / max(0.5 * spread, 0.5 * Deg)));
		}

		[branch] if (show.parhelic > 0.0 && abs(dy) < 4.0 * Deg && absAz > 100.0 * Deg && absAz < 140.0 * Deg && daylight > 0.0)
		{
			float spot = exp(-Sq((absAz - 120.0 * Deg) / (2.5 * Deg))) * exp(-Sq(dy / (1.2 * Deg)));
			color += Parhelia120Intensity * show.parhelic * spot * (1.0 - smoothstep(20.0 * Deg, 45.0 * Deg, lightElev));
		}

		[branch] if (lightElev > 0.0 && lightElev < 32.5 * Deg && viewElev > 50.0 * Deg)
		{
			float3 band = CzaSpectrum(viewElev, cosH, sqrt(Sq(1.0 * Deg) + Sq(discBlur)));
			float span = sqrt(saturate((cos(absAz) - 0.5) * 2.0));
			float fade = smoothstep(0.0, 10.0 * Deg, lightElev) * (1.0 - smoothstep(24.0 * Deg, 32.0 * Deg, lightElev));
			color += Saturate(CzaIntensity * show.plates * band * span * fade, CzaSaturation * colorLoss);
		}

		[branch] if (show.parhelic > 0.0 && abs(dy) < 4.0 * Deg && absAz < ParhelicReach * Deg && daylight > 0.0)
		{
			float width = lerp(0.5, 1.2, show.wobble) * Deg;
			float band = exp(-Sq(dy / width));
			float fromDog = lerp(0.25, 1.0, smoothstep(20.0 * Deg, 26.0 * Deg, absAz)) * smoothstep(3.0 * Deg, 8.0 * Deg, absAz);
			float reach = lerp(1.0, 0.3, smoothstep(26.0 * Deg, 70.0 * Deg, absAz));
			reach *= 1.0 - smoothstep(0.6 * ParhelicReach * Deg, ParhelicReach * Deg, absAz);
			float wisp = smoothstep(0.25, 0.8, ValueNoise(float3(az * 9.0, dy * 25.0, time * 0.02)));
			float lowSun = 1.0 - smoothstep(30.0 * Deg, 50.0 * Deg, lightElev);
			color += ParhelicIntensity * show.parhelic * band * fromDog * reach * lowSun * lerp(0.3, 1.0, wisp);
		}

		const float pillar = SharedData::atmosphericOpticsSettings.Moons.z;
		float disc = max(sunRadius, discRadius);
		float rimElev = lightElev - disc;
		[branch] if (pillar * show.plates > 0.0 && rimElev < 22.0 * Deg && absAz < 10.0 * Deg + discRadius)
		{
			float h = absAz * cos(viewElev);
			float y = viewElev - max(lightElev, 0.0);
			float low = 1.0 - smoothstep(0.0, 8.0 * Deg, rimElev);
			float shape;
			[branch] if (moon)
			{
				float2 p = float2(h, viewElev - lightElev) / disc;
				float r = length(p);
				float up = max(p.y, 0.0);
				float width = exp(-Sq(p.x / (0.55 * exp(-up / 4.0) + 0.15)));
				float height = p.y >= 0.0 ? exp(-up / 1.5) : exp(p.y / 1.1) * step(0.0, viewElev);
				float base = 0.6 * exp(-max(r - 1.0, 0.0) / 0.3) * exp(-Sq(p.x / 0.55));
				shape = MoonPillarGain * (width * height + base) * smoothstep(0.95, 1.0, r);
			}
			else
			{
				float foot = exp(-abs(y) / (3.0 * Deg));
				float core = max(0.6 * Deg, 1.2 * sunRadius) * (1.0 + 0.6 * foot);
				float width = 0.5 * exp(-Sq(h / core)) + 0.5 * exp(-Sq(h / (3.0 * core)));
				float upLength = lerp(3.0, 6.0, show.plates) * (1.0 + 0.5 * low) * Deg;
				float height = y >= 0.0 ? exp(-y / upLength) : exp(y / (2.5 * Deg)) * step(0.0, viewElev);
				shape = width * height * (1.0 + 0.5 * foot);
			}
			float streaks = lerp(moon ? 0.88 : 0.7, 1.0, ValueNoise(float3(h / Deg * 2.5, y / Deg * 0.15, time * 0.03)));
			float fade = smoothstep(-5.0 * Deg, -1.0 * Deg, lightElev) * (1.0 - smoothstep(12.0 * Deg, 22.0 * Deg, rimElev)) * smoothstep(PillarFadeEnd, PillarFadeStart, y);
			color += PillarIntensity * pillar * (1.0 + 2.0 * low) * show.plates * shape * streaks * fade;
		}

		[branch] if (SparkleIntensity > 0.0 && theta < 40.0 * Deg && daylight > 0.0)
			color += SparkleIntensity * show.plates * (1.0 - show.washout) * Sparkles(viewDir, theta, time);

		[branch] if (all(color <= 0.0) && darken <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);
		float amount = smoothstep(-0.5 * Deg, 3.0 * Deg, viewElev) * Patches(viewDir, time);
		amount *= (1.0 - 0.35 * show.washout) * SharedData::atmosphericOpticsSettings.Look.z;
		return float4(color * LightTint(lightColor, colorShare) * amount, 1.0 - darken * amount);
	}

	float4 Combine(float4 a, float4 b, float scale)
	{
		return float4(a.rgb + b.rgb * scale, a.a * lerp(1.0, b.a, scale));
	}

	float3 ApplyOptics(float3 sceneSky, float4 optics, float minLuma = 0.0)
	{
		[branch] if (optics.a >= 1.0 && all(optics.rgb <= 0.0)) return sceneSky;
		float3 sky = ColorManagement::SceneToLinear(sceneSky);
		float3 halo = Color::LinearSRGBToWorking(optics.rgb);
		return ColorManagement::LinearToScene(max(sky * optics.a + halo * max(Color::RGBToLuminance(sky), minLuma), 0.0));
	}

	float MoonTwilight(float3 sunDir) { return smoothstep(-0.035, -0.105, sunDir.z); }

	bool MoonHalosVisible(float3 sunDir)
	{
		const float4 moons = SharedData::atmosphericOpticsSettings.Moons;
		return MoonTwilight(sunDir) > 0.0 && any(SharedData::atmosphericOpticsSettings.MoonLight > 0.0) && (moons.w > 0.0 || moons.y > 0.0);
	}

	struct Moon
	{
		float3 dir;
		float3 color;
		float radius;
	};

	Moon MakeMoon(float3 dir, float3 color, float radius)
	{
		Moon moon;
		moon.dir = normalize(dir);
		moon.color = color;
		moon.radius = radius;
		return moon;
	}

	float MoonFloor(float3 masserColor, float3 secundaColor)
	{
		return MoonLightShare * max(Color::RGBToLuminance(ColorManagement::SceneToLinear(max(masserColor, 0.0))), Color::RGBToLuminance(ColorManagement::SceneToLinear(max(secundaColor, 0.0))));
	}

	float2 MoonScale(float fade) { return SharedData::atmosphericOpticsSettings.MoonLight * fade * float2(MasserHaloScale, SecundaHaloScale); }

	float3 Airy(float3 x)
	{
		x = max(x, 1e-3);
		float3 x2 = x * x;
		float3 small = x * (0.5 - x2 * (1.0 / 16.0 - x2 * (1.0 / 384.0 - x2 / 18432.0)));
		float3 large = sqrt(0.63662 / x) * cos(x - 2.35619);
		return abs(2.0 * lerp(small, large, smoothstep(2.6, 3.4, x)) / x);
	}

	float3 Corona(float3 viewDir, Moon moon, float droplet)
	{
		float theta = acos(clamp(dot(viewDir, moon.dir), -1.0, 1.0));
		float edge = max(theta - moon.radius, 0.0);
		[branch] if (theta < 0.85 * moon.radius || edge > 11.0 * Deg) return 0.0;
		float3 x = Math::PI * droplet * edge / float3(0.65, 0.55, 0.45);
		float even = step(0.75, frac(SharedData::atmosphericOpticsSettings.Moons.x * 12.9898));
		float spread = lerp(0.1, 0.03, even);
		float3 ring = 0.5 * (Airy((1.0 - spread) * x) + Airy((1.0 + spread) * x)) * exp(-x.g / lerp(3.5, 7.0, even));
		ring *= smoothstep(lerp(7.0, 11.0, even) * Deg, lerp(4.5, 8.0, even) * Deg, edge) * smoothstep(0.85 * moon.radius, moon.radius, theta);
		float inner = exp(-x.g / 1.2);
		ring *= 1.0 - 0.3 * inner;
		float3 tint = lerp(LightTint(moon.color, MoonColorShare), float3(0.94, 0.98, 1.06), inner);
		return CoronaIntensity * max(Saturate(ring, CoronaSaturation * lerp(1.0, 1.4, even)), 0.0) * tint;
	}

	float4 RenderMoons(float3 viewDir, Moon masser, Moon secunda, float time, float fade)
	{
		const float2 light = MoonScale(fade) * SharedData::atmosphericOpticsSettings.Moons.w;
		float4 moons = float4(0.0, 0.0, 0.0, 1.0);
		[branch] if (light.x > 0.0)
			moons = Combine(moons, Render(viewDir, masser.dir, masser.color, min(masser.radius, MoonBlurRadius), time, true, masser.radius), light.x);
		[branch] if (light.y > 0.0)
			moons = Combine(moons, Render(viewDir, secunda.dir, secunda.color, min(secunda.radius, MoonBlurRadius), time, true, secunda.radius), light.y);
		return moons;
	}

	float3 RenderCoronas(float3 viewDir, Moon masser, Moon secunda, float cloud, float droplet, float fade)
	{
		const float amount = SharedData::atmosphericOpticsSettings.Moons.y * cloud;
		[branch] if (amount <= 0.0) return 0.0;
		const float2 light = amount * MoonScale(fade);
		float3 corona = 0.0;
		[branch] if (light.x > 0.0)
			corona += light.x * Corona(viewDir, masser, droplet);
		[branch] if (light.y > 0.0)
			corona += light.y * Corona(viewDir, secunda, droplet);
		return corona;
	}

	Moon VanillaMasser() { return MakeMoon(SharedData::MasserDirection.xyz, SharedData::MasserColor.xyz, SkyMasserRadius); }
	Moon VanillaSecunda() { return MakeMoon(SharedData::SecundaDirection.xyz, SharedData::SecundaColor.xyz, SkySecundaRadius); }
	float VanillaMoonFloor() { return VanillaMoonGain * MoonFloor(SharedData::MasserColor.xyz, SharedData::SecundaColor.xyz); }

	float3 ApplySky(float3 sceneSky, float3 viewDir)
	{
		const float time = SharedData::atmosphericOpticsSettings.Time;
		const float3 sunDir = normalize(SharedData::SunDirection.xyz);
		const float sunGain = SharedData::atmosphericOpticsSettings.Look.w;
		float3 color = sceneSky;
		[branch] if (sunGain > 0.0)
		{
			float4 sun = Render(viewDir, sunDir, SharedData::SunColor.xyz, SkySunRadius, time);
			color = ApplyOptics(color, Combine(float4(0.0, 0.0, 0.0, 1.0), sun, sunGain));
		}
		[branch] if (MoonHalosVisible(sunDir))
			color = ApplyOptics(color, RenderMoons(viewDir, VanillaMasser(), VanillaSecunda(), time, MoonTwilight(sunDir)), VanillaMoonFloor());
		return color;
	}

	float3 ApplyClouds(float4 cloud, float3 viewDir)
	{
		const float3 sunDir = normalize(SharedData::SunDirection.xyz);
		[branch] if (cloud.a <= 0.0 || !MoonHalosVisible(sunDir)) return cloud.rgb;
		const float thin = smoothstep(0.0, 0.3, cloud.a) * (1.0 - 0.6 * cloud.a);
		const float droplet = SharedData::atmosphericOpticsSettings.Moons.x;
		const float3 corona = RenderCoronas(viewDir, VanillaMasser(), VanillaSecunda(), thin, droplet, MoonTwilight(sunDir));
		return ApplyOptics(cloud.rgb, float4(corona, 1.0), VanillaMoonFloor());
	}
}
#endif
