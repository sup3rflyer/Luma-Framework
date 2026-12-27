#ifndef BR_FINAL_COMPOSITE_INPUTS_HLSL
#define BR_FINAL_COMPOSITE_INPUTS_HLSL

// Constants and textures of "PostEffectSimHDRAndDOF", last pass

cbuffer Globals : register(b0)
{
	float fFXAAEdgeThresholdMin : packoffset(c0.x);
	float fFXAAEdgeThreshold : packoffset(c0.y);
	float fFXAAEdgeSharpness : packoffset(c0.z);
	float fFXAAPixelRange : packoffset(c0.w);
	float4 vRecipScreenSize : packoffset(c1);
	float4 vViewInfo : packoffset(c2);
	float fDistantBlurZThreshold : packoffset(c3.x);
	float fFar : packoffset(c3.y);
	float fDistantBlurIntensity : packoffset(c3.z);
	float2 SimulateHDRParams : packoffset(c4.x);
	float fKIDSToneCurveType : packoffset(c4.z);
	float fKIDSDOFType : packoffset(c4.w);
	float fBloomWeight : packoffset(c5.x);
	float fStarWeight : packoffset(c5.y);
	float fLensFlareWeight : packoffset(c5.z);
	float4 vLightShaftPower : packoffset(c6);
	float3 vColorScale : packoffset(c7);
	float3 vSaturationScale : packoffset(c8);
	float2 vScreenSize : packoffset(c9);
	float4 vSpotParams : packoffset(c10);
	float fLimbDarkening : packoffset(c11.x);
	float fLimbDarkeningWeight : packoffset(c11.y);
	float fGamma : packoffset(c11.z);
}

SamplerState smplScene : register(s0);
SamplerState smplZ : register(s1);
SamplerState smplBlurFront : register(s2);
SamplerState smplAdaptedLumCur : register(s3);
SamplerState smplDOFMerge : register(s4);
SamplerState smplBlurBack : register(s5);
SamplerState smplBlurHexFront : register(s6);
SamplerState smplBlurHexBack : register(s7);
SamplerState smplEffectScene : register(s8);
SamplerState smplBloom : register(s9);
SamplerState smplStar : register(s10);
SamplerState smplFlare : register(s11);
SamplerState smplLightShaftLinWork2 : register(s12);
Texture2D<float4> smplScene_Tex : register(t0);
Texture2D<float4> smplZ_Tex : register(t1);
Texture2D<float4> smplBlurFront_Tex : register(t2);
Texture2D<float4> smplAdaptedLumCur_Tex : register(t3);
Texture2D<float4> smplDOFMerge_Tex : register(t4);
Texture2D<float4> smplBlurBack_Tex : register(t5);
Texture2D<float4> smplBlurHexFront_Tex : register(t6);
Texture2D<float4> smplBlurHexBack_Tex : register(t7);
Texture2D<float4> smplEffectScene_Tex : register(t8);
Texture2D<float4> smplBloom_Tex : register(t9);
Texture2D<float4> smplStar_Tex : register(t10);
Texture2D<float4> smplFlare_Tex : register(t11);
Texture2D<float4> smplLightShaftLinWork2_Tex : register(t12);

// Vignette scalar depends only on UV — compute once per pixel and reuse across GradeWithVignette() calls!
float GradeVignette(float2 uv)
{
	const float2 fromCenter = uv * vScreenSize - vSpotParams.xy;
	const float distance2 = dot(fromCenter, fromCenter);
	const float outside = sqrt(distance2) - vSpotParams.z;
	const float spot = outside <= 0.0 ? 1.0 : saturate(vSpotParams.w / outside);
	const float limb = fLimbDarkening / (distance2 + fLimbDarkening);
	return (1.0 - fLimbDarkeningWeight) + limb * limb * spot * fLimbDarkeningWeight;
}

float3 GradeWithVignette(float3 color, float vignette)
{
	color *= vColorScale;
	color = lerp(dot(color, float3(0.29891, 0.58661, 0.11448)), color, vSaturationScale);
	return color * vignette;
}

// Color scale, saturation and vignette, the last steps before the tone curve
float3 Grade(float3 color, float2 uv)
{
	return GradeWithVignette(color, GradeVignette(uv));
}

#endif // BR_FINAL_COMPOSITE_INPUTS_HLSL
