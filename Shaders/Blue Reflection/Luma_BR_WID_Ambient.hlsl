// Ambient-only replacement for the game's "wid" pass (0x2E6CAA73) when Shadows::DrawMask draws
// Luma_BR_ShadowMask into alpha (only_alpha) and runs the second pass with RGB-only write mask (no_alpha).
// Reproduces 0x2E6CAA73's exact o0.rgb LPV + cubemap ambient lighting and sky-depth discard (sDepth == 1.0),
// while stripping all ~1,370 instructions and 64 shadow-map PCF fetches that only fed the masked-out o0.a.

cbuffer _Globals : register(b0)
{
	float4 ambLit                     : packoffset(c0);
	row_major float4x4 mW2S[4]        : packoffset(c1);
	float4 vSMOf[4]                   : packoffset(c17);
	float4 vS2VZ                      : packoffset(c21);
	float4 vSMDF                      : packoffset(c22);
	float4 scSMD[4]                   : packoffset(c23);
	float4 scSM2D[4]                  : packoffset(c27);
	float4 sdplane                    : packoffset(c31);
	row_major float4x4 mTrsW2LPV[4]   : packoffset(c32);
	row_major float4x4 mTrsW2LPVSR[4] : packoffset(c48);
	int    nLPV3DDepth                : packoffset(c64.x);
	float  fDiffuseScale              : packoffset(c64.y);
	float  fNormalDir                 : packoffset(c64.z);
	int    nNumCascadeLevels          : packoffset(c64.w);
	float4 fSHBlendRegion             : packoffset(c65);
	float3 vAmdLerpParam              : packoffset(c66);
	float4 vAmbParam                  : packoffset(c67);
	float4 vAmbDifScl                 : packoffset(c68);
	row_major float4x4 mV2W           : packoffset(c69);
	row_major float4x4 mP2W           : packoffset(c73);
};

SamplerState __smpsLPVBuffer : register(s4);
SamplerState __smpsDepth     : register(s5);
SamplerState __smpsGBuf0     : register(s6);
SamplerState __smpsAmbDif    : register(s8);

Texture2DArray<float4> sLPVBuffer : register(t4);
Texture2D<float4>      sDepth     : register(t5);
Texture2D<float4>      sGBuf0     : register(t6);
TextureCube<float4>    sAmbDif    : register(t8);

float4 main(float4 svPosition : SV_Position, float4 clip : TEXCOORD0) : SV_Target0
{
	const float2 uv = clip.xy * float2(0.5, -0.5) + float2(0.5, 0.5);
	const float depth = sDepth.Sample(__smpsDepth, uv).x;
	if (depth == 1.0) discard;

	float4 worldPos = mul(float4(clip.xy, depth, 1.0), mP2W);
	worldPos /= worldPos.w;

	const float2 oct = sGBuf0.Sample(__smpsGBuf0, uv).xy * 2.0 - 1.0;
	float3 viewNormal = float3(oct, 1.0 - abs(oct.x) - abs(oct.y));
	if (viewNormal.z < 0.0)
	{
		const float2 signOct = float2(oct.x >= 0.0 ? 1.0 : -1.0, oct.y >= 0.0 ? 1.0 : -1.0);
		viewNormal.xy = signOct * (1.0 - abs(oct.yx));
	}
	const float3 worldNormal = mul(normalize(viewNormal), (float3x3)mV2W);

	const float3 lpvPos = mul(worldPos, mTrsW2LPV[0]).xyz;
	const float3 lpvSR = mul(worldPos, mTrsW2LPVSR[0]).xyz;
	const float3 srCentered = lpvSR - 0.5;

	float lpvWeight;
	if (fSHBlendRegion.x == 0.0)
	{
		const float maxAbs = max(abs(srCentered.x), max(abs(srCentered.y), abs(srCentered.z)));
		lpvWeight = (maxAbs > 0.5) ? 0.0 : 1.0;
	}
	else
	{
		const float3 dMin = min(lpvSR, fSHBlendRegion.xxx);
		const float3 dMax = min(1.0 - lpvSR, fSHBlendRegion.xxx);
		const float3 d = min(dMin, dMax);
		lpvWeight = saturate(min(d.x, min(d.y, d.z)) / fSHBlendRegion.x);
	}

	const float depthN = float(nLPV3DDepth);
	const float zScaled = depthN * lpvPos.z;
	const float z0 = floor(zScaled);
	const float z1 = float(min(nLPV3DDepth - 1, int(z0) + 1));

	// Hoisted outside the lpvWeight branch to match 0x2E6CAA73's uniform-gradient texture sampling
	const float4 shR0 = sLPVBuffer.Sample(__smpsLPVBuffer, float3(lpvPos.xy, z0));
	const float4 shR1 = sLPVBuffer.Sample(__smpsLPVBuffer, float3(lpvPos.xy, z1));
	const float4 shG0 = sLPVBuffer.Sample(__smpsLPVBuffer, float3(lpvPos.xy, z0 + depthN));
	const float4 shG1 = sLPVBuffer.Sample(__smpsLPVBuffer, float3(lpvPos.xy, z1 + depthN));
	const float4 shB0 = sLPVBuffer.Sample(__smpsLPVBuffer, float3(lpvPos.xy, z0 + depthN + depthN));
	const float4 shB1 = sLPVBuffer.Sample(__smpsLPVBuffer, float3(lpvPos.xy, z1 + depthN + depthN));

	float3 lpvIrradiance = float3(0.0, 0.0, 0.0);
	[branch]
	if (lpvWeight != 0.0)
	{
		const float3 nDir = worldNormal * fNormalDir;
		const float4 shBasis = float4(0.886227, -1.023327 * nDir.y, 1.023327 * nDir.z, -1.023327 * nDir.x);
		const float zFrac = zScaled - z0;
		const float4 shR = lerp(shR0, shR1, zFrac);
		const float4 shG = lerp(shG0, shG1, zFrac);
		const float4 shB = lerp(shB0, shB1, zFrac);
		lpvIrradiance.x = lpvWeight * max(dot(shR, shBasis), 0.0);
		lpvIrradiance.y = lpvWeight * max(dot(shG, shBasis), 0.0);
		lpvIrradiance.z = lpvWeight * max(dot(shB, shBasis), 0.0);
	}

	const float3 lpvCol = lpvIrradiance * fDiffuseScale;
	const float3 cubeRaw = sAmbDif.Sample(__smpsAmbDif, worldNormal).rgb * vAmbParam.x;
	const float3 cubeCol = cubeRaw * vAmbDifScl.rgb;

	const float srDist = length(srCentered);
	const float blendT = saturate(vAmdLerpParam.x * srDist - vAmdLerpParam.y);

	const float3 modeAdd = lpvCol + cubeCol;
	const float3 modeLerp = lerp(lpvCol, cubeCol, blendT);
	const float3 modeAddWeighted = lpvCol + cubeCol * blendT;

	float3 ambient = lpvCol;
	if (vAmdLerpParam.z < 2.0) ambient = modeAddWeighted;
	if (vAmdLerpParam.z < 1.0) ambient = modeLerp;
	if (vAmdLerpParam.z < 0.0) ambient = modeAdd;

	return float4(ambient + ambLit.rgb, 1.0);
}
