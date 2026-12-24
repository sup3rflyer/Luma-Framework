// Replaces package "s4" separable screen-space SSS shaders:
//   SSS_VERTICAL == 0 -> 0x3C27882E (horizontal pass)
//   SSS_VERTICAL == 1 -> 0xF8E03A4B (vertical pass, also adds specular dSSSSSpecular.rgb)
//
// Fixes the close-up "shell echo" ghost outlines on skin (e.g. hands, fingers, jaw, neck) caused by
// the game's original s4 shader stamping sparse taps across silhouettes, while preserving vanilla's
// cool, porcelain edge attenuation (where outside-skin black taps attenuate red scatter widest).

#define EDGE_LOSS 1.0
#define SUBTAPS 4

#ifndef SSS_VERTICAL
#define SSS_VERTICAL 0
#endif

cbuffer Globals : register(b0)
{
	float4 vCamRange : packoffset(c0);
	float4 kernel[40] : packoffset(c1); // xyz = color weight, w = signed offset
	int samplenum : packoffset(c41.x);
	float sssWidth : packoffset(c41.y);
	float scnInvScl : packoffset(c41.z);
}

SamplerState __smpdSSSSDS : register(s0);
SamplerState __smpdSSSSAlbedo : register(s1);
SamplerState __smpdSSSSSpecular : register(s2);

Texture2D<float4> dSSSSDS : register(t0);       // 24-bit RGB8 encoded hardware depth
Texture2D<float4> dSSSSAlbedo : register(t1);   // Skin diffuse radiance
Texture2D<float4> dSSSSSpecular : register(t2); // rgb = specular (added in V pass), a = SSS strength mask

float DecodeLinearDepth(float2 uv)
{
	// Exact game decoding from 0x3C27882E / 0xF8E03A4B (sign-preserving zero guard: vCamRange.x may be negative!)
	const float3 raw = round(dSSSSDS.SampleLevel(__smpdSSSSDS, uv, 0).xyz * 255.0);
	const float encoded = dot(raw, float3(0.00390625, 0.000015258789, 0.0));
	const float denom = encoded + vCamRange.x;
	const float safeDenom = abs(denom) < 1e-6 ? (denom < 0.0 ? -1e-6 : 1e-6) : denom;
	return vCamRange.y / safeDenom;
}

float4 main(
	float4 pos : SV_Position0,
	float4 uv : TEXCOORD0) : SV_Target0
{
	const float2 tc = uv.zw;
	const float4 centerAlbedo = max(dSSSSAlbedo.SampleLevel(__smpdSSSSAlbedo, tc, 0), 0.0);
	const float4 centerSpec = dSSSSSpecular.SampleLevel(__smpdSSSSSpecular, tc, 0);
	const float centerMask = centerSpec.w;

	// Non-skin pixels or scenes with scatter disabled: bypass completely without touching them
	if (centerMask <= 0.001 || samplenum <= 1 || sssWidth == 0.0)
	{
#if SSS_VERTICAL
		return float4(centerSpec.rgb + centerAlbedo.rgb, centerAlbedo.w);
#else
		return centerAlbedo;
#endif
	}

	const float centerZ = DecodeLinearDepth(tc);
	// Game's UV step scale: (1 / vCamRange.w) / (linZ * scnInvScl) * sssWidth * mask * (1/3)
	const float safeW = abs(vCamRange.w) < 1e-6 ? 1e-6 : abs(vCamRange.w);
	const float safeZScale = max(abs(centerZ * scnInvScl), 1e-5);
	const float uvStep = (1.0 / safeW) / safeZScale * abs(sssWidth) * centerMask * 0.333333;

	const int count = clamp(samplenum, 1, 40);

	// Bilateral depth tolerance in world units (~1.5 cm at close-up, scaling gently with distance)
	const float depthSigma = max(1.5, abs(centerZ) * 0.015);
	const float invDepthSigma2 = 1.0 / (depthSigma * depthSigma);

	const float2 axis = SSS_VERTICAL ? float2(0.0, uvStep) : float2(uvStep, 0.0);

	uint width, height;
	dSSSSAlbedo.GetDimensions(width, height);
	const float pixels = SSS_VERTICAL ? height : width;

	float3 accum = centerAlbedo.rgb * kernel[0].rgb;

	[loop]
	for (int i = 1; i < count; i++)
	{
		const float3 kw = max(kernel[i].rgb, 0.0);
		if (all(kw <= 0.0)) continue;
		// Each kernel weight stands for the stretch up to halfway to its neighbours: spread it over that stretch, so a wide kernel leaves no ghost copies
		const float off = kernel[i].w;
		const float before = (i > 1 && kernel[i - 1].w * off > 0.0) ? 0.5 * (kernel[i - 1].w + off) : (off < 0.0 ? off : 0.5 * off);
		const float after = (i + 1 < count && kernel[i + 1].w * off > 0.0) ? 0.5 * (kernel[i + 1].w + off) : (off > 0.0 ? off : 0.5 * off);
		// 4 taps over that stretch. The game's samplers here don't filter, so the taps that land in the same pixel are read once, with their weights added up
		const float4 along = lerp(before, after, (float4(0.0, 1.0, 2.0, 3.0) + 0.5) / SUBTAPS);
		const float4 cell = floor(((SSS_VERTICAL ? tc.y : tc.x) + uvStep * along) * pixels);
		const float3 same = float3(cell.xyz == cell.yzw); // The pixels are in order: equal ones are next to each other
		const float4 taps = float4(
			1.0 + same.x * (1.0 + same.y * (1.0 + same.z)),
			(1.0 - same.x) * (1.0 + same.y * (1.0 + same.z)),
			(1.0 - same.y) * (1.0 + same.z),
			1.0 - same.z);
		[loop]
		for (int j = 0; j < SUBTAPS; j++)
		{
			if (taps[j] == 0.0) continue;
			const float2 tap = tc + axis * along[j];
			// Beside the skin the input is black, as in the game: thin parts and edges lose light, red most, preserving vanilla's cool porcelain tone.
			float3 col = max(dSSSSAlbedo.SampleLevel(__smpdSSSSAlbedo, tap, 0).rgb, 0.0);
			if (any(col > 0.0))
			{
				const float dz = DecodeLinearDepth(tap) - centerZ;
				col = lerp(centerAlbedo.rgb, col, exp(-dz * dz * invDepthSigma2));
			}
			else
			{
				col = centerAlbedo.rgb * (1.0 - EDGE_LOSS);
			}
			accum += kw * col * (taps[j] * (1.0 / SUBTAPS));
		}
	}

#if SSS_VERTICAL
	return float4(centerSpec.rgb + accum, centerAlbedo.w);
#else
	return float4(accum, centerAlbedo.w);
#endif
}
