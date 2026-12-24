// The cloud layer of the sky (cloudplane 0x27591952), with smooth shapes instead of the corners of a stretched 1024x1024 texture with 8 bits.
// The game turns a noise texture into cloud heights ("cloudheight", 0x25A4CF48) and stores them in another texture of the same size, which then covers the whole sky: up to 40 screen pixels per texel at 4K.
// Here the heights come straight from the noise, for every pixel, with a smooth filter and two finer layers of the same noise. Shapes, motion, light and colours are the original's.
// The light's way through the clouds is measured between the steps too, which removes the rings.
// "ORIGINAL" is only for "cloud_test": the same as the game's shader

cbuffer CloudPlane : register(b0)
{
	float4 litDir : packoffset(c0);
	float4 litCol : packoffset(c1);
	float4 ambLit : packoffset(c2);
	float4 vEye : packoffset(c3);
	int4 hFogType[3] : packoffset(c4);
	float4 cHFog[3] : packoffset(c7);
	float4 hFogParam[3] : packoffset(c10);
	float4 hFogFlucPrms[60] : packoffset(c13); // Only x
	float4 Scat[4] : packoffset(c73);
	float4 vTraceParams : packoffset(c77);
	float4 vTraceDeltaScale : packoffset(c78);
}
cbuffer CloudHeight : register(b1) // Of "cloudheight"
{
	float4 vThreshold;
	float4 vSharpness;
	float4 vThinness;
	float4 vHeightScale;
}
Texture2D<float4> sCloud : register(t0);
Texture2D<float4> sNoise : register(t1);
SamplerState smplCloud : register(s0); // Linear, wraps around

#ifndef DETAIL
#define DETAIL 1.0
#endif
#ifndef SHIFT // For "cloud_test"
#define SHIFT 0.0
#endif
#ifndef SOFTNESS
#define SOFTNESS 0.032
#endif

// Cubic B-spline with 4 taps
float SmoothNoise(float2 uv, float2 size)
{
	const float2 position = uv * size - 0.5, base = floor(position), f = position - base, g = 1.0 - f;
	const float2 w0 = g * g * g / 6.0, w1 = (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0, w3 = f * f * f / 6.0, w2 = 1.0 - w0 - w1 - w3;
	const float2 s0 = w0 + w1, s1 = w2 + w3, p0 = (base - 0.5 + w1 / s0) / size, p1 = (base + 1.5 + w3 / s1) / size;
	return (sNoise.SampleLevel(smplCloud, p0, 0).r * s0.x + sNoise.SampleLevel(smplCloud, float2(p1.x, p0.y), 0).r * s1.x) * s0.y
		+ (sNoise.SampleLevel(smplCloud, float2(p0.x, p1.y), 0).r * s0.x + sNoise.SampleLevel(smplCloud, p1, 0).r * s1.x) * s1.y;
}

float4 Heights(float noise)
{
	// Clouds begin softly around the threshold, instead of with a corner right at it. The same amount of cloud
	static const float Softness = SOFTNESS;
	const float4 above = noise - vThreshold, soft = saturate(above / (2.0 * Softness) + 0.5);
	const float4 depth = above > Softness ? above : soft * soft * Softness;
	return pow(max(1.0 - exp2(-saturate(depth) * vSharpness), 0.0000001), vThinness) * vHeightScale;
}

float4 main(float4 pos : SV_Position0, float4 position : TEXCOORD0, float4 clip : TEXCOORD1, float4 uvs : TEXCOORD2, float4 color : TEXCOORD3, float2 scatter : TEXCOORD4) : SV_Target0
{
	const float4 layers = max(1.0 - 4.0 * abs(color.w - float4(0.25, 0.5, 0.75, 1.0)), 0.0); // Which of the 4 channels
	const float2 uv = uvs.xy;
	const float3 to_light = litDir.xyz * vTraceParams.x / min(litDir.y, -0.0001);
	float2 trace = to_light.xz * vTraceDeltaScale.xy;
	const float trace_length = max(length(trace), 0.0000001);
	trace *= min(trace_length, vTraceParams.y) / trace_length;

#ifdef ORIGINAL
	const float alpha = dot(layers, sCloud.Sample(smplCloud, uv));
	float inside = min(alpha, 0.0625);
	[loop] for (int i = 1; i < 16; i++)
	{
		const float height = dot(layers, sCloud.SampleLevel(smplCloud, uv + trace * 0.066667 * i, 0));
		inside += min(max(height - i * 0.0625, 0.0), 0.0625);
	}
#else
	float2 size;
	sNoise.GetDimensions(size.x, size.y);
	// Minimum threshold among active cloud channels; below (minActiveThresh - SOFTNESS) cloud height is 0
	float minActiveThresh = 1e9;
	if (layers.x > 0.0) minActiveThresh = min(minActiveThresh, vThreshold.x);
	if (layers.y > 0.0) minActiveThresh = min(minActiveThresh, vThreshold.y);
	if (layers.z > 0.0) minActiveThresh = min(minActiveThresh, vThreshold.z);
	if (layers.w > 0.0) minActiveThresh = min(minActiveThresh, vThreshold.w);
	const float activeCutoff = minActiveThresh - SOFTNESS;

	// Finer layers: the noise on itself, 5 and 25 times as fine, turned, so that it still wraps around. They fade out before their texels get smaller than a pixel, or they would shimmer
	const float2 moved = uv + SHIFT;
	const float2 footprint = float2(length(ddx(uv)), length(ddy(uv))) * size;
	const float texels = max(footprint.x, footprint.y);
	const float fineWeight = 0.05 * saturate(1.5 - texels * 5.0) * DETAIL;
	const float finestWeight = 0.035 * saturate(1.5 - texels * 25.0) * DETAIL;
	float noise = SmoothNoise(moved, size);
	// If base noise cannot reach activeCutoff even with maximum possible detail contribution, skip fine/finest fetches & Heights()
	if (noise + 0.51 * (max(fineWeight, 0.0) + max(finestWeight, 0.0)) <= activeCutoff)
		return 0.0;
	[branch] if (fineWeight > 0.0)
	{
		const float2 fine = float2(moved.x * 3.0 - moved.y * 4.0, moved.x * 4.0 + moved.y * 3.0);
		noise += (SmoothNoise(fine, size) - 0.5) * fineWeight;
	}
	[branch] if (finestWeight > 0.0)
	{
		const float2 finest = float2(moved.x * 7.0 - moved.y * 24.0, moved.x * 24.0 + moved.y * 7.0);
		noise += (SmoothNoise(finest, size) - 0.5) * finestWeight;
	}
	if (noise <= activeCutoff) return 0.0;
	const float alpha = dot(layers, Heights(noise));
	if (alpha <= 0.0005) return 0.0;

	// How far the light goes through the cloud. The surface is soft for the light too, wider than a step: otherwise every bump draws a thin line of shadow onto the next
	static const uint Steps = 24;
	static const float Surface = 0.12;
	float inside = 0.5 * saturate(alpha / Surface + 0.5) / Steps;
	[loop] for (uint i = 1; i <= Steps; i++)
	{
		const float t = float(i) / Steps;
		const float n = SmoothNoise(uv + trace * t * (16.0 / 15.0), size);
		if (n > activeCutoff)
		{
			const float height = dot(layers, Heights(n));
			inside += smoothstep(-0.5, 0.5, (height - t) / Surface) * saturate(height / 0.02) / Steps;
		}
	}
#endif

	const float light = exp2(-length(to_light) * inside * vTraceParams.z);
	float3 cloud = (litCol.xyz * light + ambLit.xyz) * color.xyz;

	// Height fog, as in the original (skip inactive/zero-alpha layers cleanly)
	[unroll] for (uint fog = 0; fog < 3; fog++)
	{
		const int fogType = hFogType[fog].x;
		const float fogAlpha = saturate(cHFog[fog].w);
		const float distFactor = saturate(clip.w * hFogParam[fog].z + hFogParam[fog].w);
		[branch] if (fogAlpha > 0.0001 && distFactor > 0.0001 && fogType >= 0 && fogType <= 2)
		{
			float height = position.y;
			[unroll] for (uint wave = 0; wave < 4; wave++)
			{
				const uint p = fog * 20 + wave * 5;
				height += (cos((position.x * hFogFlucPrms[p + 1].x + hFogFlucPrms[p + 2].x) * 6.283185) + cos((position.z * hFogFlucPrms[p + 3].x + hFogFlucPrms[p + 4].x) * 6.283185)) * hFogFlucPrms[p].x;
			}
			float amount = saturate(height * hFogParam[fog].x + hFogParam[fog].y);
			if (fogType == 1)
				amount = 1.0 - exp2(-1.442695 * amount);
			else if (fogType == 2)
				amount = 1.0 - exp2(-1.442695 * amount * amount);
			amount *= fogAlpha * distFactor;
			cloud = lerp(cloud, cHFog[fog].xyz, amount);
		}
	}

	// Scattering in the air in front of the clouds
	const float towards = dot(normalize(vEye.xyz - position.xyz), litDir.xyz);
	const float3 air = min(exp2(Scat[0].xyz * exp2(-1.442695 * scatter.y) * scatter.x), 1.0);
	const float invSqrtScat = rsqrt(max(Scat[2].w * towards + Scat[3].w, 0.0001));
	const float3 glow = (Scat[3].xyz * (invSqrtScat * invSqrtScat * invSqrtScat) + (towards * towards + 1.0) * Scat[2].xyz + Scat[1].xyz) * light * vTraceParams.w;
	return float4((cloud - glow) * air + glow, alpha);
}
