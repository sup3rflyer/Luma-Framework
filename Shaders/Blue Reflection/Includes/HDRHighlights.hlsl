#ifndef BR_HDR_HIGHLIGHTS_HLSL
#define BR_HDR_HIGHLIGHTS_HLSL

// HDR output adds light on top of the finished SDR image, which stays what it is: the interface is blended onto it exactly like in the original, and turning HDR off gives the reference.
// Rules (from the owner and Mel Kishida's pictures):
//  - Highlights must grow organically out of the scene (smooth RenoDX-style rolloff, no sharp "pasted-on" highlight knee).
//  - Preserve Mel Kishida's warm peach/golden and pastel blue/lavender highlight chroma instead of turning bright highlights silvery grey.
//  - The white core of self-luminous effects (like glowing fragments) stays solid and luminous without revealing underlying ray intersections.
//  - Dark and middle tones remain anchored to SDR.

// Brightness of an effect (linear, as the game draws it) from where its light starts to be evened out, to where it is completely
static const float2 effects_core_range = float2(1.0, 3.0);
// Where the evened out light turns white on its way to the center, whatever its color. In SDR only the rays get there
static const float2 white_hot_range = float2(2.0, 6.0);
// Light sources: brightness (linear, after exposure) at which they have half of their extra light. Haze and faint glow far below stay as they are in SDR
static const float glow_knee = 0.8;

bool HDRHighlightsEnabled()
{
	return LumaSettings.DisplayMode == 1 && LumaSettings.GameSettings.HDRHighlights > 0.0;
}

// The light in the effects layer. Sprites that cover the scene (smoke, fog, leaves) show what a lit surface could show too, only what goes beyond that is light
float3 GetEffectsLight(float3 effects, float transmittance)
{
	return max(effects - (1.0 - saturate(transmittance)) * 0.5, 0.0);
}

float EffectsCoreWeight(float3 light)
{
	return smoothstep(effects_core_range.x, effects_core_range.y, max3(light));
}

// "core" holds the blurred square of the effects and the blurred weight
float3 GetEffectsCore(float4 core, float3 effects)
{
	const float3 even = sqrt(max(core.rgb, 0.0) / max(core.a, 0.00001));
	return lerp(effects, even, saturate(core.a * 2000.0)); // Sparks of a pixel or two keep their own value
}

// The game's tone curve is made for lit surfaces: it presses a light of 3 to 9 times white into the last bit of the range. Real light sources get that range back here.
// "light" is linear and graded. Returns how much to add, in multiples of SDR white: nothing at first, then in proportion to the light.
float GetGlow(float3 light)
{
	const float m = max(max3(light), 0.0);
	return m * m * m * m / (m * m * m + glow_knee * glow_knee * glow_knee) * LumaSettings.GameSettings.HDREffects * min(LumaSettings.GameSettings.HDRHighlights, 1.0);
}

// Returns the gamma-2.2-encoded additive delta to add on top of the SDR image "encoded" (added by Luma_BR_HDRCopy).
// "color" is the linear input of the tone curve, "glow" the extra light of light sources, "white_hot" how far an effect core turns luminous white.
float3 HDRHighlights(float3 encoded, float3 color, float glow, float white_hot, float white, float type, float gamma)
{
	const float hdrStrength = max(LumaSettings.GameSettings.HDRHighlights, 0.0);
	if (hdrStrength <= 0.0 && glow <= 0.0) return 0.0;

	// Display-referred linear light (1.0 = paper white), matching Luma's DisplayComposition gamma-2.2 decode
	const float3 sdr = pow(max(encoded, 0.0), 2.2);
	const float3 extended = pow(KIDSEncode(KIDSToneCurveExtended(color, white, type), gamma), 2.2);
	const float3 limited = pow(saturate(KIDSEncode(KIDSToneCurve(color, white, type), gamma)), 2.2);

	// Check whether any channel rises above SDR or glow is active
	const float extLuma = GetLuminance(extended);
	const float limLuma = GetLuminance(limited);
	const float rawGain = max(extLuma / max(limLuma, 1e-4), 1.0);
	const float maxExtRatio = max3(extended / max(sdr, 1e-4));
	if (rawGain <= 1.0001 && maxExtRatio <= 1.0001 && glow <= 0.0) return 0.0;

	// Use the per-channel C2-continuous scene extension so warm sunlight, peach skin, and pastel sky
	// naturally keep their authentic Mel Kishida chromaticity instead of scaling desaturated SDR grey.
	const float3 baseExt = max(extended, sdr);
	float3 sceneHdr = lerp(sdr, baseExt, saturate(hdrStrength));
	if (hdrStrength > 1.0)
	{
		sceneHdr *= pow(rawGain, (hdrStrength - 1.0) * 0.5);
	}

	// Soft, hue-preserving painterly shoulder on lit scene highlights (before self-luminous glow),
	// so sunlit walls/clothes roll off airily instead of going harsh/metallic while reserving top headroom for real light sources.
	const float peak = max(PeakWhiteNits / max(GamePaperWhiteNits, 1.0), 1.001);
	const float scenePeak = min(peak, 1.0 + (peak - 1.0) * 0.65);
	const float sceneShoulder = 1.0 + (scenePeak - 1.0) * 0.25;
	const float sceneLuma = GetLuminance(sceneHdr);
	if (sceneLuma > sceneShoulder)
	{
		const float span = max(scenePeak - sceneShoulder, 1e-4);
		const float compressed = sceneShoulder + span * (1.0 - exp(-(sceneLuma - sceneShoulder) / span));
		sceneHdr *= compressed / sceneLuma;
	}

	// Preserve luminous white-hot cores specifically for intense self-luminous effects (e.g. glowing fragments)
	const float sdrSaturation = 1.0 - min3(sdr) / max(max3(sdr), 1e-6);
	const float coreWhite = saturate(white_hot) * (1.0 - smoothstep(0.55, 0.92, sdrSaturation));
	float3 result = lerp(sceneHdr, max3(sceneHdr), coreWhite);

	// Add self-luminous effect & emission energy in its preserved chromaticity
	if (glow > 0.0)
	{
		result *= 1.0 + glow / max(max3(result), 1e-4);
	}

	// Final display-peak rolloff in the top ~28% of headroom so peak light sources never hard-clip
	const float displayShoulder = 1.0 + (peak - 1.0) * 0.72;
	const float peakChannel = max3(result);
	if (peakChannel > displayShoulder)
	{
		const float span = max(peak - displayShoulder, 1e-4);
		const float compressed = displayShoulder + span * (1.0 - exp(-(peakChannel - displayShoulder) / span));
		result *= compressed / peakChannel;

		// Very subtle perceptual rolloff only right at display peak to avoid single-channel clipping
		const float nearPeak = saturate((compressed - displayShoulder) / span);
		const float gentleDesat = smoothstep(0.55, 1.0, nearPeak) * 0.16;
		const float resLuma = GetLuminance(result);
		result = lerp(result, resLuma.xxx, gentleDesat);
	}

	result = clamp(max(result, sdr), 0.0, peak);
	return pow(result, 1.0 / 2.2) - encoded;
}

#endif // BR_HDR_HIGHLIGHTS_HLSL
