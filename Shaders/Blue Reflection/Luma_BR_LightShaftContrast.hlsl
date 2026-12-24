// Drawn over the finished light shafts (after 0x732D11CD) while "Smooth Light Shafts" is on, see "light_shafts.h"
// Pulls the rays and the gaps between them apart, around the average of their neighbours to both sides. The light as a whole stays the same, and so does its falloff along the rays.
// Without the steps of the original the rays have the same contrast as before, but no hard edges any more. This gives their definition back (owner, 2026-12-20).

cbuffer Globals : register(b0)
{
	float4 vLightShaftLightPos : packoffset(c0); // xy: clip space position of the light
}

cbuffer Contrast : register(b1)
{
	float contrast;      // 1 = unchanged
	float temporalAlpha; // 1 = no temporal blend (default / tests); < 1 = variance-clamped temporal stabilization under DLAA jitter
	float2 pad;
}

SamplerState smplLightShaft : register(s0); // Bilinear, clamp
Texture2D<float4> shafts : register(t0);
Texture2D<float4> prevShafts : register(t1);

static const float WIDTH = 0.1; // How far the neighbours reach: radians around the light, or screen heights if it is far outside of the picture
static const int SAMPLES = 8;   // To each side

void main(
	float4 pos : SV_Position0,
	float2 uv : TEXCOORD0,
	out float4 outColor : SV_Target0)
{
	float2 size;
	shafts.GetDimensions(size.x, size.y);
	const float2 square = float2(size.x / size.y, 1.0); // To units of the screen height
	const float2 toLight = (vLightShaftLightPos.xy * float2(0.5, -0.5) + 0.5 - uv) * square;
	const float distance = max(length(toLight), 1e-4);
	const float2 across = float2(-toLight.y, toLight.x) / distance * (WIDTH * min(distance, 1.0)) / square;

	const float4 center = shafts.SampleLevel(smplLightShaft, uv, 0);
	float3 sum = center.rgb;
	float weights = 1.0;
	for (int i = 1; i <= SAMPLES; i++)
	{
		const float t = (float)i / SAMPLES;
		const float weight = exp(-4.5 * t * t);
		const float2 uvP = uv + across * t;
		const float2 uvM = uv - across * t;
		// Do not CLAMP-repeat off-screen border pixels into the cross-ray average (prevents bright flickering edge rims!)
		const float wP = weight * step(0.0, uvP.x) * step(uvP.x, 1.0) * step(0.0, uvP.y) * step(uvP.y, 1.0);
		const float wM = weight * step(0.0, uvM.x) * step(uvM.x, 1.0) * step(0.0, uvM.y) * step(uvM.y, 1.0);
		sum += shafts.SampleLevel(smplLightShaft, uvP, 0).rgb * wP + shafts.SampleLevel(smplLightShaft, uvM, 0).rgb * wM;
		weights += wP + wM;
	}
	const float3 average = sum / max(weights, 1e-5);
	const float borderTaper = smoothstep(0.0, 0.025, min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y)));
	const float effContrast = lerp(1.0, contrast, borderTaper);
	float3 enhanced = max(average + (center.rgb - average) * effContrast, 0.0);

	// Variance-clamped temporal stabilization when DLAA sub-pixel jitter is active (kills 1-pixel wisteria foliage strobing with zero camera-pan smearing!)
	if (temporalAlpha > 0.001 && temporalAlpha < 0.999)
	{
		const float2 invSize = 1.0 / max(size, float2(1.0, 1.0));
		float3 nMin = enhanced, nMax = enhanced;
		const float2 offs[4] = { float2(invSize.x, 0), float2(-invSize.x, 0), float2(0, invSize.y), float2(0, -invSize.y) };
		[unroll]
		for (int k = 0; k < 4; k++)
		{
			const float3 nb = max(shafts.SampleLevel(smplLightShaft, uv + offs[k], 0).rgb, 0.0);
			const float3 nbEnh = max(average + (nb - average) * contrast, 0.0);
			nMin = min(nMin, nbEnh);
			nMax = max(nMax, nbEnh);
		}
		const float3 hist = max(prevShafts.SampleLevel(smplLightShaft, uv, 0).rgb, 0.0);
		// Scale clamp margin proportionally to local HDR shaft radiance so 1..5+ linear light-bleed shafts stay temporally stable
		// instead of collapsing to a tiny fixed 0.015 clamp that passes whole-ray flicker straight through!
		const float localLum = max(dot(enhanced, float3(0.2126, 0.7152, 0.0722)), dot(average, float3(0.2126, 0.7152, 0.0722)));
		const float3 relPad = (localLum * 0.22 + 0.025).xxx;
		const float3 margin = max((nMax - nMin) * 0.50, relPad);
		const float3 clampedHist = clamp(hist, max(nMin - margin, 0.0), nMax + margin);
		enhanced = lerp(clampedHist, enhanced, temporalAlpha);
	}
	outColor = float4(enhanced, center.a);
}
