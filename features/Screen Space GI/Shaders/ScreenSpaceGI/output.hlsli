#ifndef SSGI_OUTPUT_HLSLI
#define SSGI_OUTPUT_HLSLI

// ssgi output is ycocg radiance with the visibility in w
#define SSGI_EPS 1e-6

float3 LinearToYCoCg(float3 color)
{
	float Y = dot(color, float3(0.25, 0.5, 0.25));
	float Co = dot(color, float3(0.5, 0.0, -0.5));
	float Cg = dot(color, float3(-0.25, 0.5, -0.25));
	return float3(Y, Co, Cg);
}

float3 YCoCgToLinear(float3 color)
{
	float t = color.x - color.z;
	float3 r;
	r.y = color.x + color.z;
	r.x = t + color.y;
	r.z = t - color.y;
	return max(r, 0.0);
}

#endif
