// Half-slices of a probe's hemisphere, from the view vector to the tangent plane; an angle in one weighs cos(to the normal) * sin(to the view vector).

#ifndef RC_SLICE_HLSLI
#define RC_SLICE_HLSLI

#include "Common/Math.hlsli"

static const uint kSliceBits = 32;

struct Slice
{
	float3 toEye;
	float3 side;      // the screen direction, square to toEye
	float2 normal;    // the surface normal along side and toEye
	float2 step;      // what a work pixel along the ray adds at view depth 1, along side and toEye
	float rayLength;  // of the probe's own view ray at view depth 1
	float weight;     // cosine-weighted size, per unit of azimuth round the view vector
};

float FastAcos(float x)
{
	const float a = abs(x);
	const float r = (Math::HALF_PI + a * (-0.2121144 + a * (0.0742610 - 0.0187293 * a))) * sqrt(saturate(1.0 - a));
	return x < 0.0 ? Math::PI - r : r;
}

// rayStep: view-space change per work pixel along the ray at view depth 1.
Slice MakeSlice(float3 P, float3 N, float3 rayStep)
{
	Slice s;
	const float3 ray = P / P.z;
	s.rayLength = length(ray);
	s.toEye = -ray / s.rayLength;
	const float along = dot(rayStep, s.toEye);
	const float3 across = rayStep - s.toEye * along;
	const float width = length(across);
	s.side = across / width;
	s.step = float2(width, along);
	s.normal = float2(dot(N, s.side), max(dot(N, s.toEye), 0.01));
	const float open = FastAcos(-s.normal.x * rsqrt(dot(s.normal, s.normal)));
	s.weight = max(0.5 * (s.normal.y + s.normal.x * open), 1e-3);
	return s;
}

// Share of the hemisphere held by the slice, up to a factor common to the probe.
float SliceArea(Slice s) { return s.weight / (s.step.x * s.step.x); }

// Share of the half-slice between the view vector and the direction whose cosine to it is c.
float SliceShare(Slice s, float c)
{
	const float a = FastAcos(clamp(c, -1.0, 1.0));
	const float sine = sqrt(saturate(1.0 - c * c));
	const bool above = s.normal.y * c + s.normal.x * sine > 0.0;
	return above ? saturate(0.5 * (s.normal.y * sine * sine + s.normal.x * (a - sine * c)) / s.weight) : 1.0;
}

// Cosine-weighted mean direction of the whole half-slice, along side and toEye; shorter than 1.
float2 SliceMean(Slice s)
{
	const float2 edge = normalize(s.normal);  // the tangent plane's sine is edge.y, its cosine -edge.x
	const float2 cube = edge * edge * edge / 3.0;
	return float2(s.normal.x * (2.0 / 3.0 + edge.x - cube.x) + s.normal.y * cube.y, s.normal.x * cube.y + s.normal.y * (1.0 / 3.0 + cube.x)) / s.weight;
}

float3 SliceToView(Slice s, float2 v) { return v.x * s.side + v.y * s.toEye; }

// The bits of a half-slice's mask between two shares of it.
uint SliceMask(float lo, float hi, float dither)
{
	const uint a = min((uint)(lo * kSliceBits + dither), kSliceBits);
	const uint b = min((uint)(hi * kSliceBits + dither), kSliceBits);
	const uint width = b > a ? b - a : 0;
	return width >= kSliceBits ? 0xFFFFFFFFu : (((1u << width) - 1u) << a);
}

float MaskShare(uint mask) { return countbits(mask) / (float)kSliceBits; }

#endif
