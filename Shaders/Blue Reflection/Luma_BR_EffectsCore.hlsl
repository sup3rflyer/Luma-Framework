#include "Includes/Common.hlsl"
#include "Includes/KIDSToneCurve.hlsl"
#include "Includes/FinalCompositeInputs.hlsl"
#include "Includes/HDRHighlights.hlsl"

// For HDR: evens out the brightest parts of the effects layer, at 1/8 resolution. The game's effects stack sprites and rays far above 1,
// and count on the screen to cut them to one solid white core. Drawn right before the final composite, with its textures bound.
// Output: the square of the effects (so that the average leans towards the hottest parts) and the weight of the area, both to be divided after the blur.

SamplerState linearSampler : register(s0);
Texture2D<float4> source : register(t0); // Our own textures

static const uint scale = 8; // Same in c++

float4 reduce_ps(float4 pos : SV_Position) : SV_Target0
{
	float2 size;
	smplEffectScene_Tex.GetDimensions(size.x, size.y);
	float4 sum = 0.0;
	[unroll] for (uint i = 0; i < 16; i++) // Between four pixels each
	{
		const float2 uv = saturate((floor(pos.xy) * scale + float2(i % 4, i / 4) * 2.0 + 1.0) / size);
		const float4 effects = smplEffectScene_Tex.SampleLevel(linearSampler, uv, 0);
		const float weight = EffectsCoreWeight(GetEffectsLight(effects.rgb, effects.a));
		const float3 limited = clamp(effects.rgb, 0.0, 100.0);
		sum += float4(limited * limited, 1.0) * weight;
	}
	return sum / 16.0;
}

float4 Blur(int2 pixel, int2 direction)
{
	int2 size;
	source.GetDimensions(size.x, size.y);
	const float2 invSize = 1.0 / float2(size);
	const float2 minUV = 0.5 * invSize;
	const float2 maxUV = 1.0 - minUV;
	const float2 centerUV = (float2(pixel) + 0.5) * invSize;
	const float2 stepUV = float2(direction) * invSize;
	const float sigma = size.y / 45.0; // 48 pixels in 4K
	const float invTwoSigma2 = -0.5 / (sigma * sigma);
	const int radius = min(int(ceil(sigma * 2.5)), 24);

	// Pairwise linear-sampled Gaussian: combines (i, i+1) into a single bilinear tap (31 -> 17 taps at 4K, mathematically identical)
	float4 sum = source.SampleLevel(linearSampler, centerUV, 0);
	float weights = 1.0;
	[loop] for (int i = 1; i <= radius; i += 2)
	{
		const float w1 = exp(float(i * i) * invTwoSigma2);
		float wPair = w1;
		float off = float(i);
		if (i + 1 <= radius)
		{
			const float w2 = exp(float((i + 1) * (i + 1)) * invTwoSigma2);
			wPair = w1 + w2;
			off = float(i) + w2 / wPair;
		}
		const float2 delta = stepUV * off;
		sum += (source.SampleLevel(linearSampler, clamp(centerUV + delta, minUV, maxUV), 0)
		      + source.SampleLevel(linearSampler, clamp(centerUV - delta, minUV, maxUV), 0)) * wPair;
		weights += 2.0 * wPair;
	}
	return sum / weights;
}

float4 blur_x_ps(float4 pos : SV_Position) : SV_Target0
{
	return Blur(int2(pos.xy), int2(1, 0));
}

float4 blur_y_ps(float4 pos : SV_Position) : SV_Target0
{
	return Blur(int2(pos.xy), int2(0, 1));
}
