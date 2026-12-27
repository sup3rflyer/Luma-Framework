#ifndef BR_KIDS_TONE_CURVE_HLSL
#define BR_KIDS_TONE_CURVE_HLSL

// The game's tone curves ("fKIDSToneCurveType"), as authored per scene. Input is the exposed and graded linear color.
//  0          extended Reinhard, "white" lifts the shoulder
//  0   - 0.2  Hable, A .22 B .30
//  0.2 - 0.3  Hable, A .15 B .50. Note that black comes out slightly negative here: .004 / .06 - .067
//  0.3 +      no curve
float3 KIDSToneCurve(float3 color, float white, float type)
{
	if (type == 0.0)
	{
		color = max(color, 0.0);
		return color * (color * white + 1.0) / (color + 1.0);
	}

	if (type < 0.3)
	{
		// Clamp negative channels produced by Grade() oversaturation (vSaturationScale > 1 on intense warm speculars)
		// before Hable division, which otherwise has zero-denominator poles at x = -0.24 and x = -1.12 (purple NaN/Inf spots!).
		color = max(color, 0.0);
		const bool low = type < 0.2;
		const float A = low ? 0.22 : 0.15;
		const float B = low ? 0.30 : 0.50;
		const float CB = low ? 0.03 : 0.05;
		const float DE = low ? 0.002 : 0.004;
		const float offset = low ? -0.0333 : -0.067;
		color = (color * (A * color + CB) + DE) / (color * (A * color + B) + 0.06) + offset;
	}
	return color * white;
}

// The constants of the two Hable variants: A, B, C * B, D * E, offset (D * F is .06 in both)
void KIDSToneCurveConstants(float type, out float A, out float B, out float CB, out float DE, out float offset)
{
	const bool low = type < 0.2;
	A = low ? 0.22 : 0.15;
	B = low ? 0.30 : 0.50;
	CB = low ? 0.03 : 0.05;
	DE = low ? 0.002 : 0.004;
	offset = low ? -0.0333 : -0.067;
}

// Smooth C2-continuous HDR continuation of the game's authored tone curve.
// Anchors darks, skin, and midtones identically to SDR up to 68% linear SDR white (~0.84 gamma-encoded),
// then transitions smoothly into proportional HDR highlight light.
float3 KIDSToneCurveExtended(float3 color, float white, float type)
{
	static const float pivot_share = 0.68; // Upper-mid anchor in linear tone-curve output (~0.84 gamma 2.2)
	if (type >= 0.3) return max(color, 0.0) * white; // No curve, already proportional

	// Extended Reinhard (type == 0) with white > 0 is already unbounded and C-infinity smooth;
	// vanilla only clipped it because the 8-bit render target saturated at 1.0.
	if (type == 0.0 && white > 0.0)
	{
		color = max(color, 0.0);
		return color * (color * white + 1.0) / (color + 1.0);
	}

	const float safe_white = max(white, 1e-4);
	float clip_value = 1.0, pivot, end, slope;
	if (type == 0.0) // Bounded Reinhard x / (x + 1) when white <= 0
	{
		const float2 value = float2(pivot_share, 0.95);
		clip_value = 0.95;
		pivot = value.x / max(1.0 - value.x, 1e-5);
		end = value.y / max(1.0 - value.y, 1e-5);
		slope = 1.0 / max((pivot + 1.0) * (pivot + 1.0), 1e-6);
	}
	else
	{
		float A, B, CB, DE, offset;
		KIDSToneCurveConstants(type, A, B, CB, DE, offset);
		clip_value = min(1.0, max((1.0 + offset) * safe_white * 0.95, 1e-3)); // A dim curve might never reach 1
		const float2 value = float2(pivot_share, 1.0) * clip_value / safe_white - offset;
		const float2 a = max(A * (1.0 - value), 1e-6);
		const float2 b = CB - B * value;
		const float2 c = DE - 0.06 * value;
		const float2 inputs = (sqrt(max(b * b - 4.0 * a * c, 0.0)) - b) / (2.0 * a);
		pivot = inputs.x;
		end = inputs.y;
		const float n = pivot * (A * pivot + CB) + DE;
		const float d = max(pivot * (A * pivot + B) + 0.06, 1e-6);
		slope = ((2.0 * A * pivot + CB) * d - n * (2.0 * A * pivot + B)) / (d * d) * safe_white;
	}
	const float width = max(end - pivot, 1e-5);
	const float safe_end = max(end, 1e-5);
	const float pivot_value = pivot_share * clip_value;
	const float end_slope = max((pivot_value + slope * width) / safe_end, slope);
	const float3 above = max(color - pivot, 0.0);
	const float3 t = min(above / width, 1.0);
	// C2-smooth quintic/cubic transition from authored slope at pivot to scene-proportional end_slope
	const float3 extended = pivot_value + slope * above + (end_slope - slope) * (width * t * t * t * (1.0 - 0.5 * t) + max(above - width, 0.0));
	return color > pivot ? extended : KIDSToneCurve(color, white, type);
}

// The game writes "pow(color, fGamma)" to an 8 bit target without any clamp, and relies on the target for two things:
// negative colors give NaN, which an UNORM target stores as 0, and everything above 1 is cut.
// Float targets do neither, so both are explicit here. The SDR result is the same as the original, with more precision.
float3 KIDSEncode(float3 color, float gamma)
{
	return pow(max(color, 0.0), gamma);
}

#endif // BR_KIDS_TONE_CURVE_HLSL
