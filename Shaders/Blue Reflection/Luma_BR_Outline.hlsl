// Replaces 0xEDA3AD64 (character cel outline pixel shader) for Steady Outlines + 50% Scene Fog Blending.
// Matches 0xEDA3AD64's exact palette/ambient/saturation math and opacity split (OUTLINE_FADED=0 opaque, OUTLINE_FADED=1 faded),
// then blends the outline 50% into the scene's exact 3-layer height fog & Rayleigh/Mie atmospheric scattering so distant
// characters in sunlit corridors and Common mist no longer show pitch-dark un-fogged ink lines while retaining a crisp silhouette hint.

#ifndef OUTLINE_FADED
#define OUTLINE_FADED 0
#endif

cbuffer Globals : register(b0)
{
	float4 ambLit         : packoffset(c0);
	float  nStageNum      : packoffset(c1.x);
	float4 vSpMap         : packoffset(c2);
	float4 vSAMap         : packoffset(c3);
	float  vATest         : packoffset(c4.x);
	uint   bOLInvisible   : packoffset(c4.y);
	float  fOLLtEfFade    : packoffset(c4.z);
	float3 vOLAmbEfScaler : packoffset(c5.x);
	float3 vOLColorScaler : packoffset(c6.x);
	float  fOLCSatFade    : packoffset(c6.w);
	float4 atColor        : packoffset(c7);
};

// Captured once per frame from heightfog (0xF6D20502 / 0xFCBACB51) + ds-cll mP2W
cbuffer LumaOutlineFog : register(b11)
{
	float4 litDir             : packoffset(c0);
	float4 fogParams          : packoffset(c1);  // xy = invScreenSize, z = fogBlend (0.50), w = mode (0=off, 1=F6D20502, 2=FCBACB51)
	float4 vEye               : packoffset(c2);
	int    hFogType[3]        : packoffset(c3);  // c3, c4, c5 (HLSL int array stride = 16 bytes -> matches game cb0[3..5]!)
	float4 cHFog[3]           : packoffset(c6);  // c6, c7, c8
	float4 hFogParam[3]       : packoffset(c9);  // c9, c10, c11
	float  hFogFlucPrms[60]   : packoffset(c12); // c12..c71 (stride = 16 bytes -> matches game cb0[12..71]!)
	float4 fog                : packoffset(c72);
	float4 Scat[4]            : packoffset(c73); // c73..c76
	float4 jitterAndPad       : packoffset(c77); // xy = DLAA jitter in full-res pixels
	row_major float4x4 mV2W   : packoffset(c78); // c78..c81
	row_major float4x4 mP2W   : packoffset(c82); // c82..c85
};

SamplerState __smpsStage0       : register(s0);
SamplerState __smpsOutlineColor : register(s2);

Texture2D<float4> sStage0       : register(t0);
Texture2D<float4> sOutlineColor : register(t2);

float ComputeHeightFogFactor(float3 worldPos, float viewDist, int fogType, float4 fogColor, float4 fogParam, int flucBase)
{
	const float alpha = saturate(fogColor.w);
	const bool used = all(isfinite(fogParam)); // The game leaves inf/nan in slots that it doesn't use
	const float distFactor = used ? saturate(viewDist * fogParam.z + fogParam.w) : 0.0;
	float result = 0.0;
	[branch]
	if (alpha > 0.0001 && distFactor > 0.0001 && fogType >= 0 && fogType <= 2)
	{
		float wave = 0.0;
		[unroll]
		for (int i = 0; i < 20; i += 5)
		{
			const float ax = (worldPos.x * hFogFlucPrms[flucBase + i + 1] + hFogFlucPrms[flucBase + i + 2]) * 6.283185;
			const float az = (worldPos.z * hFogFlucPrms[flucBase + i + 3] + hFogFlucPrms[flucBase + i + 4]) * 6.283185;
			wave += (cos(ax) + cos(az)) * hFogFlucPrms[flucBase + i];
		}
		float h = saturate((wave + worldPos.y) * fogParam.x + fogParam.y);
		if (fogType == 1)
			h = 1.0 - exp2(h * -1.442695);
		else if (fogType == 2)
			h = 1.0 - exp2(h * h * -1.442695);
		result = h * alpha * distFactor;
	}
	return result;
}

float4 main(
	float4 pos                 : SV_Position,
	float4 tc0                 : TEXCOORD0,
	float4 tc1                 : TEXCOORD1,
	float3 tc2                 : TEXCOORD2,
	nointerpolation int matIdx : TEXCOORD3) : SV_Target0
{
	const float lineAlpha = tc2.x;
#if OUTLINE_FADED
	if (lineAlpha > 0.999) discard;
#else
	if (lineAlpha < 0.999) discard;
#endif

	if (bOLInvisible != 0u) discard;

	float alphaTestVal = 1.0;
	if (nStageNum > 0.5)
	{
		alphaTestVal = saturate(sStage0.Sample(__smpsStage0, tc1.xy).a * vSAMap.y + vSAMap.z);
	}
	if (alphaTestVal - vATest < 0.0) discard;

	const float palU = (float(matIdx) + 0.5) * 0.00390625;
	float3 col = sOutlineColor.Sample(__smpsOutlineColor, float2(palU, 0.5)).rgb * vOLColorScaler;

	const float3 ambMul = lerp(float3(1.0, 1.0, 1.0), ambLit.rgb * vOLAmbEfScaler, saturate(fOLLtEfFade));
	col *= ambMul;

	const float maxC = saturate(max(col.z, max(col.y, col.x)) - 0.001960);
	const float3 satMask = float3(col.x >= maxC ? 1.0 : 0.0, col.y >= maxC ? 1.0 : 0.0, col.z >= maxC ? 1.0 : 0.0);
	col = lerp(col, col * satMask, saturate(fOLCSatFade));

	// Blend cel outline into scene height fog + atmospheric scattering (50% strength so distant characters stay readable yet grounded in haze)
	[branch]
	if (fogParams.w > 0.5 && fogParams.z > 0.001)
	{
		float2 ndc = float2(pos.x * fogParams.x * 2.0 - 1.0, 1.0 - pos.y * fogParams.y * 2.0);
		ndc -= jitterAndPad.xy * float2(2.0, -2.0) * fogParams.xy;
		const float4 wh = mul(float4(ndc, pos.z, 1.0), mP2W);
		const float3 worldPos = wh.xyz / max(abs(wh.w), 1e-6) * (wh.w >= 0.0 ? 1.0 : -1.0);
		const float viewDist = max(dot(mV2W[2].xyz, mV2W[3].xyz - worldPos), 0.0);
		float fogDist = viewDist * fog.x + fog.y;
		if (fog.x > 1e-9 && fog.y < 0.0)
		{
			const float startDist = -fog.y / fog.x;
			const float halfW = min(startDist * 0.80, 750.0);
			const float t0 = startDist - halfW;
			const float t1 = startDist + halfW;
			if (viewDist <= t0) fogDist = 0.0;
			else if (viewDist < t1)
			{
				const float span = max(t1 - t0, 1e-3);
				const float u = (viewDist - t0) / span;
				const float u2 = u * u;
				fogDist = span * (u2 * u - 0.5 * u2 * u2) * fog.x;
			}
		}

		const float f0 = ComputeHeightFogFactor(worldPos, viewDist, hFogType[0], cHFog[0], hFogParam[0], 0);
		const float f1 = ComputeHeightFogFactor(worldPos, viewDist, hFogType[1], cHFog[1], hFogParam[1], 20);
		const float f2 = ComputeHeightFogFactor(worldPos, viewDist, hFogType[2], cHFog[2], hFogParam[2], 40);

		[branch]
		if (fogDist > 0.0 || (f0 + f1 + f2) > 0.0001)
		{
			const float3 viewDir = normalize(vEye.xyz - worldPos);
			const float cosTheta = dot(viewDir, litDir.xyz);
			const float3 ext = saturate(exp2(fogDist * Scat[0].xyz));
			const float phaseDenom = max(Scat[2].w * cosTheta + Scat[3].w, 0.0001);
			const float invSqrtPhase = rsqrt(phaseDenom);
			const float miePhase = invSqrtPhase * invSqrtPhase * invSqrtPhase;
			const float rayleighPhase = cosTheta * cosTheta + 1.0;
			const float3 inscatter = Scat[2].xyz * rayleighPhase + Scat[3].xyz * miePhase + Scat[1].xyz;

			float3 fogged = col;
			if (fogParams.w > 1.5)
			{
				// 0xFCBACB51 variant: height fog colors themselves are scattered
				fogged = lerp(fogged, lerp(inscatter, cHFog[0].xyz, ext), f0);
				fogged = lerp(fogged, lerp(inscatter, cHFog[1].xyz, ext), f1);
				fogged = lerp(fogged, lerp(inscatter, cHFog[2].xyz, ext), f2);
			}
			else
			{
				// 0xF6D20502 standard variant: 3-layer height fog followed by atmospheric scattering
				fogged = lerp(fogged, cHFog[0].xyz, f0);
				fogged = lerp(fogged, cHFog[1].xyz, f1);
				fogged = lerp(fogged, cHFog[2].xyz, f2);
				fogged = lerp(inscatter, fogged, ext);
			}

			col = lerp(col, max(fogged, 0.0), saturate(fogParams.z));
		}
	}

	const float4 r0 = float4(col, saturate(lineAlpha));
	const float4 r1 = saturate(atColor - 1.0);
	const float4 r2 = saturate(atColor);
	return r0 * r2 + r1;
}
