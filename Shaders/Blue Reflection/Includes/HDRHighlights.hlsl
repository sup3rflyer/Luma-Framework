#ifndef BR_HDR_HIGHLIGHTS_HLSL
#define BR_HDR_HIGHLIGHTS_HLSL

// fxc flags the early return inside MacLeodBoynton::SolvePurity() as X4000 (potentially uninitialized).
#pragma warning(disable : 4000)

#include "../../Includes/ColorGradingLUT.hlsl"
#include "../../Includes/CInfinityRolloff.hlsl"
#include "../../Includes/Reinhard.hlsl"
#include "../../Includes/MacLeodBoynton.hlsl"

// HDR output adds light on top of the finished SDR image, which stays what it is: the interface is blended onto it exactly like in the original, and turning HDR off gives the reference.
// Modern RenoDX / Luma HDR pipeline tailored to Mel Kishida's art direction:
//  - Exact dark & midtone SDR anchoring (0..68% linear SDR white is untouched; converges cleanly to SDR as peak -> paper white).
//  - Display-peak-independent highlight desaturation in CIE 2006 MacLeod-Boynton cone space (BT.2020), preserving dominant-wavelength
//    hues so bright blues stay true sky-blue (no Oklab purple drift) and warm peach/pastel highlights bloom organically instead of turning grey.
//  - Single unified C-infinity BT.2020 display rolloff up to 100% of display PeakWhiteNits (no artificial 65% scene cap, no BT.709 blue collapse).
//  - Exact transfer-function round-trip with Luma_DisplayComposition and independent UI Paper White (UI_DRAW_TYPE == 2).
//  - Solid white-hot luminous cores for intense self-luminous effects (glowing fragments) without revealing underlying ray intersections.

// Brightness of an effect (linear, as the game draws it) from where its light starts to be evened out, to where it is completely
static const float2 effects_core_range = float2(1.0, 3.0);
// Where the evened out light turns white on its way to the center, whatever its color. In SDR only the rays get there
static const float2 white_hot_range = float2(2.0, 6.0);
// Light sources: brightness (linear, after exposure) at which they have half of their extra light. Haze and faint glow far below stay as they are in SDR
static const float glow_knee = 0.8;

// Exact decode/encode matching Luma_DisplayComposition.hlsl for POST_PROCESS_SPACE_TYPE == 0
float3 DecodeLikeDisplayComposition(float3 color)
{
#if GAMMA_CORRECTION_RANGE_TYPE == 1
	return ColorGradingLUTTransferFunctionOutCorrected(color, VANILLA_ENCODING_TYPE, GAMMA_CORRECTION_TYPE);
#else
	return ColorGradingLUTTransferFunctionOut(color, GAMMA_CORRECTION_TYPE);
#endif
}

float3 EncodeLikeDisplayComposition(float3 color)
{
#if GAMMA_CORRECTION_TYPE >= 2
	return linear_to_gamma(color, GCT_MIRROR);
#elif GAMMA_CORRECTION_RANGE_TYPE == 1
	return ColorGradingLUTTransferFunctionInCorrected(color, GAMMA_CORRECTION_TYPE, VANILLA_ENCODING_TYPE);
#else
	return ColorGradingLUTTransferFunctionIn(color, GAMMA_CORRECTION_TYPE, true);
#endif
}

bool HDRHighlightsEnabled()
{
	return LumaSettings.DisplayMode == 1 && (LumaSettings.GameSettings.HDRHighlights > 0.0 || abs(GamePaperWhiteNits - UIPaperWhiteNits) > 0.5);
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
// "light" is linear and graded. Returns additive display-referred linear light in the source's own chromaticity (multiples of SDR white).
float3 GetGlowEnergy(float3 light)
{
	const float3 pos = max(light, 0.0);
	const float m = max3(pos);
	if (m <= 1e-6) return 0.0;
	const float mag = m * m * m * m / (m * m * m + glow_knee * glow_knee * glow_knee) * LumaSettings.GameSettings.HDREffects * min(LumaSettings.GameSettings.HDRHighlights, 1.0);
	return pos * (mag / m);
}

// Returns the display-composition-encoded additive delta to add on top of the SDR image "encoded" (added by Luma_BR_HDRCopy).
// "color" is the linear input of the tone curve, "glowEnergy" the extra linear light of light sources, "white_hot" how far an effect core turns luminous white.
float3 HDRHighlights(float3 encoded, float3 color, float3 glowEnergy, float white_hot, float white, float type, float gamma, bool sameAsSdr = false)
{
	const float peak = max(PeakWhiteNits / max(GamePaperWhiteNits, 1.0), 1.001);
	const float uiScale = max(GamePaperWhiteNits, 1.0) / max(UIPaperWhiteNits, 1.0);
	const bool needsUiScale = abs(uiScale - 1.0) > 1e-4;

	// Smoothly converge to exact SDR when PeakWhite approaches GamePaperWhite (zero headroom)
	const float headroomScale = smoothstep(1.0, 1.25, peak);
	const float hdrStrength = max(LumaSettings.GameSettings.HDRHighlights, 0.0) * headroomScale;
	const float3 scaledGlow = glowEnergy * headroomScale;
	const bool hasGlow = max3(scaledGlow) > 1e-5;

	// Display-referred linear light (1.0 = GamePaperWhite), matching Luma_DisplayComposition's decode
	const float3 sdr = pow(max(encoded, 0.0), 2.2);

	if (hdrStrength <= 0.0 && !hasGlow)
	{
		if (!needsUiScale) return 0.0;
		return EncodeLikeDisplayComposition(sdr * uiScale) - encoded;
	}

	const float3 extended = pow(KIDSEncode(KIDSToneCurveExtended(color, white, type), gamma), 2.2);
	const float3 limited = sameAsSdr ? sdr : pow(saturate(KIDSEncode(KIDSToneCurve(color, white, type), gamma)), 2.2);

	const float extLuma = GetLuminance(extended);
	const float limLuma = GetLuminance(limited);
	const float rawGain = max(extLuma / max(limLuma, 1e-4), 1.0);
	const float maxExtRatio = max3(extended / max(sdr, 1e-4));
	const bool hasWcg = min3(color) < -1e-4 && GetLuminance(color) > 1e-4;

	if (rawGain <= 1.0001 && maxExtRatio <= 1.0001 && !hasGlow && !hasWcg)
	{
		if (!needsUiScale) return 0.0;
		return EncodeLikeDisplayComposition(sdr * uiScale) - encoded;
	}

	// C2-continuous scene highlight extension anchored to SDR below 68% linear white
	const float3 baseExt = max(extended, sdr);
	float3 result = lerp(sdr, baseExt, saturate(hdrStrength));
	if (hdrStrength > 1.0)
	{
		result *= pow(rawGain, (hdrStrength - 1.0) * 0.5);
	}

	// Preserve valid BT.2020 wide-gamut chromaticity from Grade() oversaturation (vSaturationScale > 1)
	if (hasWcg && hdrStrength > 0.0)
	{
		const float3 wcg2020 = max(BT709_To_BT2020(color), 0.0);
		const float3 clipped2020 = max(BT709_To_BT2020(max(color, 0.0)), 0.0);
		const float wcgY = GetLuminance(wcg2020, CS_BT2020);
		const float clipY = GetLuminance(clipped2020, CS_BT2020);
		if (wcgY > 1e-5 && clipY > 1e-5)
		{
			const float3 wcgMatched = wcg2020 * (clipY / wcgY);
			const float3 res2020 = max(BT709_To_BT2020(result), 0.0);
			const float resY = GetLuminance(res2020, CS_BT2020);
			const float3 wcgScaled = wcgMatched * (resY / clipY);
			const float wcgWeight = saturate(hdrStrength) * smoothstep(0.0, 0.15, resY);
			result = BT2020_To_BT709(lerp(res2020, wcgScaled, wcgWeight));
		}
	}

	// Preserve luminous white-hot cores specifically for intense self-luminous effects (e.g. glowing fragments)
	const float sdrSaturation = 1.0 - min3(sdr) / max(max3(sdr), 1e-6);
	const float coreWhite = saturate(white_hot) * (1.0 - smoothstep(0.55, 0.92, sdrSaturation));
	result = lerp(result, max3(result).xxx, coreWhite);

	// Add self-luminous effect & emission energy in its true chromaticity (or white-hot inside clipping cores)
	if (hasGlow)
	{
		const float3 glowDirected = lerp(scaledGlow, max3(scaledGlow).xxx, coreWhite);
		result += glowDirected;
	}

	// Convert to BT.2020 working space for perceptual highlight dechroma & unified display rolloff
	float3 color2020 = max(BT709_To_BT2020(result), 0.0);

	// Stage 1 (Display-peak-independent highlight desaturation in CIE 2006 MacLeod-Boynton cone space):
	// Takes purity rolloff from a soft per-channel ReinhardPiecewise(5.0, 1.5) while keeping true cone-space hue
	// (hue_strength = 0) so bright blues never drift purple and warm peach/pastel highlights bloom cleanly.
	const float dechroma = saturate(LumaSettings.GameSettings.HDRHighlightDechroma);
	[branch]
	if (dechroma > 0.0 && max3(color2020) > 1.5)
	{
		color2020 = MacLeodBoynton::HueAndPurityEmulationBT2020(
			color2020,
			Reinhard::ReinhardPiecewise(color2020, 5.0, 1.5),
			0.0,
			dechroma);
	}

	// Stage 2 (Unified C-infinity BT.2020 display peak rolloff):
	// Uses 100% of available display headroom up to PeakWhiteNits with zero double-compression and zero BT.709 blue collapse.
	// Identity up to the lower 35% of HDR headroom (or 85% of peak on low-headroom displays), then C-infinity asymptotic to peak.
	const float anchor = min(1.0 + (peak - 1.0) * 0.35, peak * 0.85);
	color2020 = Tonemap::CInfinityRollOff::MaxChannel(color2020, peak, max(anchor, 1.0), 1.5);
	color2020 = clamp(color2020, 0.0, peak);

	result = BT2020_To_BT709(color2020);
	result = IsNaN_Strict(result) ? sdr : result;

#if UI_DRAW_TYPE == 2
	// Pre-scale relative to UIPaperWhite so UI drawn onto RT0 lands at UIPaperWhite while scene lands at GamePaperWhite
	result *= uiScale;
#endif

	return EncodeLikeDisplayComposition(result) - encoded;
}

#endif // BR_HDR_HIGHLIGHTS_HLSL
