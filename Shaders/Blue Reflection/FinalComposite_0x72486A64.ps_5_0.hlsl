#include "Includes/Common.hlsl"
#include "Includes/KIDSToneCurve.hlsl"
#include "Includes/FinalCompositeInputs.hlsl"
#include "Includes/HDRHighlights.hlsl"
#include "Includes/DepthOfField.hlsl"

// "PostEffectSimHDRAndDOF", last pass: FXAA, exposure, depth of field, effects, bloom, color grading, vignette and tone curve.
// Same math as the original shader, see "KIDSEncode()" for the only difference. The second output is the light above SDR white, for HDR.

// The effects averaged over their brightest area, see "Luma_BR_EffectsCore". Only bound when the second target is
Texture2D<float4> effectsCore : register(t13);
// What surfaces give off by themselves, with smaller versions for blurred areas, see "Luma_BR_Emission". Can be empty
Texture2D<float4> emission : register(t24);
SamplerState smplTrilinear : register(s15); // The game's samplers only read the largest version of a texture
// The new depth of field. Empty while "Improved Depth of Field" is off: then the game's own is used
Texture2D<float4> dofNearFine : register(t14);
Texture2D<float4> dofBehindFine : register(t15);
Texture2D<float4> dofNearWide : register(t16);
Texture2D<float4> dofBehindWide : register(t17);
Texture2D<float4> dofNearBroad : register(t18);
Texture2D<float4> dofBehindBroad : register(t19);
Texture2D<float2> dofGuideFine : register(t20);
Texture2D<float2> dofGuideWide : register(t21);
Texture2D<float2> dofGuideBroad : register(t22);
Texture2D<float4> dofEffectsSlope : register(t23);
Texture2D<float4> dofEffectsBlur : register(t25);

float FXAALuma(float2 rg)
{
	return rg.y * 1.963211 + rg.x;
}

// FXAA 3.11 console style, on the unexposed linear scene
float3 FXAA(float2 uv, float4 uvCornersA, float4 uvCornersB)
{
	const float3 center = smplScene_Tex.Sample(smplScene, uv).rgb;
	const float lumaA = FXAALuma(smplScene_Tex.Sample(smplScene, uvCornersA.xy).rg);
	const float lumaB = FXAALuma(smplScene_Tex.Sample(smplScene, uvCornersA.zw).rg);
	const float lumaC = FXAALuma(smplScene_Tex.Sample(smplScene, uvCornersB.xy).rg);
	const float lumaD = FXAALuma(smplScene_Tex.Sample(smplScene, uvCornersB.zw).rg);
	const float lumaM = FXAALuma(center.rg);

	const float lumaMin = min(lumaM, min(min(lumaD, lumaC), min(lumaB, lumaA)));
	const float lumaMax = max(lumaM, max(max(lumaD, lumaC), max(lumaB, lumaA)));
	const bool flat_area = (lumaMax - lumaMin) < max(lumaMax * fFXAAEdgeThreshold, fFXAAEdgeThresholdMin);
	if (flat_area)
		return center;

	float2 dir = float2((lumaC + lumaD) - (lumaA + lumaB), (lumaA + lumaC) - (lumaB + lumaD));
	dir /= max(sqrt(dot(dir, dir)), 1e-6);
	const float dirMin = min(abs(dir.x), abs(dir.y)) * fFXAAEdgeSharpness + 0.001;
	const float2 dir2 = clamp(dir / dirMin, -fFXAAPixelRange, fFXAAPixelRange);
	const float2 near_offset = dir * vRecipScreenSize.zw;
	const float2 far_offset = fFXAAPixelRange * vRecipScreenSize.xy * dir2;

	const float3 near_sum = smplScene_Tex.Sample(smplScene, uv - near_offset).rgb + smplScene_Tex.Sample(smplScene, uv + near_offset).rgb;
	const float3 far_sum = smplScene_Tex.Sample(smplScene, uv - far_offset).rgb + smplScene_Tex.Sample(smplScene, uv + far_offset).rgb;

	const float3 wide = near_sum * 0.25 + far_sum * 0.25;
	const float wideLuma = FXAALuma(wide.rg);
	return (wideLuma < lumaMin || lumaMax < wideLuma) ? near_sum * 0.5 : wide;
}

// Circle of confusion (stored around 0.5) to blend weight
float DOFWeight(float coc)
{
	return saturate((1.0 / (max(1.0 - 2.0 * abs(coc - 0.5), 0.0) + 0.00001) - 1.0) * 0.25);
}

// The layers of the depth of field are rounded up to whole pixels, so at some resolutions (900 lines) they reach beyond the edge of the picture
float2 DOFLayerUV(float2 uv, uint divisor)
{
	uint2 size;
	smplDOFMerge_Tex.GetDimensions(size.x, size.y);
	return uv * size / ((size + divisor - 1) / divisor * divisor);
}

float4 BlendDOF(float4 scene, float4 front, float4 back)
{
	float4 color = lerp(scene, scene.a < 0.5 ? scene : back, DOFWeight(scene.a));
	return lerp(color, front, DOFWeight(front.a));
}

void main(
	float4 pos : SV_Position0,
	float2 uv : TEXCOORD0,
	float4 uvCornersA : TEXCOORD1,
	float4 uvCornersB : TEXCOORD2,
	out float4 outColor : SV_Target0,
	out float4 outHighlights : SV_Target1)
{
	float4 scene;
	float3 sceneColor;
	[branch]
	if (LumaData.GameData.DLAA > 0.5)
		sceneColor = smplScene_Tex.SampleLevel(smplScene, uv, 0).rgb;
	else
		sceneColor = FXAA(uv, uvCornersA, uvCornersB);
	scene.rgb = sceneColor * smplAdaptedLumCur_Tex.Sample(smplAdaptedLumCur, float2(0.25, 0.5)).x;
	scene.a = smplDOFMerge_Tex.Sample(smplDOFMerge, uv).w;

	float4 effects = smplEffectScene_Tex.Sample(smplEffectScene, uv);
	float blurred = 0.0; // Spread of the depth of field, see "DOFVariance"

	if (fKIDSDOFType == 0.0)
	{
		const float2 fine = DOFLayerUV(uv, 2), wide = DOFLayerUV(uv, 4), broad = DOFLayerUV(uv, 8);
		const float4 near_fine = dofNearFine.SampleLevel(smplBlurBack, fine, 0), near_wide = dofNearWide.SampleLevel(smplBlurBack, wide, 0), near_broad = dofNearBroad.SampleLevel(smplBlurBack, broad, 0);
		const float4 behind_fine = dofBehindFine.SampleLevel(smplBlurBack, fine, 0), behind_wide = dofBehindWide.SampleLevel(smplBlurBack, wide, 0);
		const DOFLayers layers = DOFCombine(near_fine, behind_fine, near_wide, behind_wide, near_broad, dofBehindBroad.SampleLevel(smplBlurBack, broad, 0));
		blurred = DOFVariance(DOFRadius(scene.a), layers.scale > 0.0 ? layers.scale : 1.0);
		if (layers.scale > 0.0)
		{
			// Skip 4 guide/slope 4K fetches when the pixel is in focus with zero near-field spread (DOFComposite change == 0, bit-exact)
			[branch] if (DOFSide(scene.a) != 0.0 || layers.near_blur.a > 1e-4)
			{
				effects = DOFEffects(effects, scene.a, dofEffectsSlope.SampleLevel(smplBlurBack, broad, 0), layers, dofGuideFine.SampleLevel(smplBlurBack, fine, 0), dofGuideWide.SampleLevel(smplBlurBack, wide, 0), dofGuideBroad.SampleLevel(smplBlurBack, broad, 0), behind_fine.a, behind_wide.a, near_fine.a + near_wide.a + near_broad.a);
			}
			// Smoothly blur out-of-focus particles, sparkles, and textures in the effects layer to match scene DoF
			// while keeping in-focus effects (blurred ~ 0, e.g. glowing fragments) completely crisp.
			uint fxBlurW, fxBlurH;
			dofEffectsBlur.GetDimensions(fxBlurW, fxBlurH);
			[branch] if (fxBlurW > 0 && blurred > 2.0)
			{
				// The blur is that of the scene behind the effect. Solid cores keep their edge: they would melt into a blurred background that they are in front of
				const float fxBlurMix = smoothstep(2.0, 20.0, blurred) * (1.0 - EffectsCoreWeight(GetEffectsLight(effects.rgb, effects.a)));
				const float4 blurredFx = dofEffectsBlur.SampleLevel(smplBlurBack, wide, 0);
				effects = lerp(effects, blurredFx, fxBlurMix);
			}
			scene = float4(DOFComposite(scene.rgb, scene.a, layers), scene.a);
		}
		else
		{
			scene = BlendDOF(scene, smplBlurFront_Tex.SampleLevel(smplBlurFront, uv, 0), smplBlurBack_Tex.SampleLevel(smplBlurBack, uv, 0));
		}
	}
	else if (fKIDSDOFType == 1.0)
	{
		scene = BlendDOF(scene, smplBlurHexFront_Tex.Sample(smplBlurHexFront, uv), smplBlurHexBack_Tex.Sample(smplBlurHexBack, uv));
	}
	else
	{
		const float depth = -vViewInfo.w / (smplZ_Tex.Sample(smplZ, uv).x + vViewInfo.z);
		const float blur = saturate((depth - fDistantBlurZThreshold) / (fFar - fDistantBlurZThreshold));
		scene = lerp(scene, smplBlurFront_Tex.Sample(smplBlurFront, uv), sqrt(saturate(blur * fDistantBlurIntensity)));
	}

	// Pre-multiplied effects layer
	float3 color = max(scene.rgb * effects.a + effects.rgb, 0.0);

	color += smplBloom_Tex.Sample(smplBloom, uv).rgb * fBloomWeight;
	if (fStarWeight > 0.0)
		color += smplStar_Tex.SampleLevel(smplStar, uv, 0).rgb * fStarWeight;
	if (fLensFlareWeight > 0.0)
		color += smplFlare_Tex.SampleLevel(smplFlare, uv, 0).rgb * fLensFlareWeight;
	color += smplLightShaftLinWork2_Tex.Sample(smplLightShaftLinWork2, uv).rgb * vLightShaftPower.rgb;

	const float vig = GradeVignette(uv);
	const float3 graded = GradeWithVignette(color, vig);

	outColor = saturate(float4(KIDSEncode(KIDSToneCurve(graded, SimulateHDRParams.x, fKIDSToneCurveType), fGamma), scene.a));

	outHighlights = 0.0;
	if (HDRHighlightsEnabled())
	{
		// No rays and sprites inside of bright cores
		const float3 rawLight = GetEffectsLight(effects.rgb, effects.a);
		const float core = EffectsCoreWeight(rawLight);
		float3 evened = effects.rgb;
		[branch] if (core > 1e-5)
			evened = lerp(effects.rgb, GetEffectsCore(effectsCore.Sample(smplBloom, uv), effects.rgb), core);
		const float3 light = (core > 1e-5) ? GetEffectsLight(evened, effects.a) : rawLight;
		float3 glowEnergy = (max3(light) > 1e-6) ? GetGlowEnergy(GradeWithVignette(light, vig)) : 0.0;
		// Never more than the scene shows there, which also gives it the scene's anti aliasing and depth of field
		// A smaller version with pixels of the width w has a spread of w * w / 4 when it is read with a linear filter: take the one that is as blurred as the picture
		const float3 surface = emission.SampleLevel(smplTrilinear, uv, 0.5 * log2(1.0 + 4.0 * blurred)).rgb;
		if (max3(surface) > 1e-6)
			glowEnergy += GetGlowEnergy(GradeWithVignette(min(surface, max(scene.rgb, 0.0)) * effects.a, vig));
		const bool sameAsSdr = (core <= 1e-5);
		const float3 hdrIn = sameAsSdr ? graded : GradeWithVignette(color + evened - effects.rgb, vig);
		outHighlights.rgb = HDRHighlights(outColor.rgb, hdrIn, glowEnergy, core * smoothstep(white_hot_range.x, white_hot_range.y, max3(light)), SimulateHDRParams.x, fKIDSToneCurveType, fGamma, sameAsSdr);
	}
}
