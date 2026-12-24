// Replaces 0xA8705B8E and 0x732D11CD while "Smooth Light Shafts" is on, see "light_shafts.h"
// Light shafts, both blurs towards the light.
// The original adds 16 copies of the picture, 3 to 30 pixels apart at 1080p in the frames with strong shafts, which show up as ripples and steps along the shafts.
// Its weights are a falloff over distance, so more samples can be placed on the same falloff: same length, brightness and colour, no steps.
// "SAMPLES" differs between the two passes on purpose (24 and 32, see "light_shafts.h"): the gaps of one are then filled by the other. No noise, so nothing can flicker.

cbuffer Globals : register(b0)
{
	float4 vLightShaftLightPos : packoffset(c0);       // xy: clip space position of the light
	float4 vLightShaftPower : packoffset(c1);          // w: length
	float2 vScreenSize : packoffset(c2);
	float4 vLightShaftBlurWeights[4] : packoffset(c3); // 16 weights, their sum is 1
}

SamplerState smplLightShaft : register(s0); // Bilinear, clamp
Texture2D<float4> smplLightShaft_Tex : register(t0);

#ifndef SAMPLES
#define SAMPLES 32
#endif

static const float ORIGINAL_SAMPLES = 16.0;

float FalloffWeight(float position) // In steps of the original
{
	position = clamp(position, 0.0, ORIGINAL_SAMPLES - 1.0);
	const uint a = (uint)position;
	const uint b = min(a + 1u, 15u);
	return lerp(vLightShaftBlurWeights[a >> 2][a & 3], vLightShaftBlurWeights[b >> 2][b & 3], position - (float)a);
}

void main(
	float4 pos : SV_Position0,
	float2 uv : TEXCOORD0,
	out float4 outColor : SV_Target0)
{
	// Fold the 4 static original weight vectors in one dot product
	const float4 wSum = vLightShaftBlurWeights[0] + vLightShaftBlurWeights[1] + vLightShaftBlurWeights[2] + vLightShaftBlurWeights[3];
	const float original = dot(wSum, 1.0);

	[branch] if (abs(vLightShaftPower.w) <= 1e-6)
	{
		outColor = smplLightShaft_Tex.SampleLevel(smplLightShaft, uv, 0) * original;
		return;
	}

	const float2 light = vLightShaftLightPos.xy * float2(0.5, -0.5) + 0.5;
	const float2 offset = (light - uv) * (2.0 * vLightShaftPower.w / vScreenSize.y); // One step of the original

	float4 sum = 0.0;
	float weights = 0.0;
	[unroll]
	for (int i = 0; i < SAMPLES; i++)
	{
		// Each original sample stands for half a step to both sides of it, so the range is -0.5 to 15.5
		const float position = (i + 0.5) * (ORIGINAL_SAMPLES / SAMPLES) - 0.5;
		const float weight = FalloffWeight(position);
		const float2 sampleUV = uv + offset * position;
		// Smoothly fade taps that march off-screen toward an off-screen sun instead of CLAMP-smearing
		// the single 1-pixel border column into a flickering vertical light-bleed bar on the screen edge!
		const float inBounds =
			smoothstep(-0.006, 0.006, sampleUV.x) * smoothstep(-0.006, 0.006, 1.0 - sampleUV.x) *
			smoothstep(-0.006, 0.006, sampleUV.y) * smoothstep(-0.006, 0.006, 1.0 - sampleUV.y);
		sum += smplLightShaft_Tex.SampleLevel(smplLightShaft, sampleUV, 0) * (weight * inBounds);
		weights += weight;
	}

	outColor = sum * (original / max(weights, 1e-6));
}
