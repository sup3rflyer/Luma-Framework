// Depth of field: a real blur whose size follows the artists' amount, instead of the game's 16 taps at a quarter of the resolution.
// Focus and amount stay the artists': the stored amount (0xA13896DC, alpha of smplDOFMerge) is used as it is. Two things are different:
//  - The game blurs everything by at least the same width, and for small amounts lays that over the sharp picture. Cutscenes ask for the full blur, but during play the backgrounds only get 25 to 70%,
//    which leaves every edge sharp with a haze around it. Here a small amount is a small blur.
//  - The game's blur is fixed in pixels, so 4K only gets half the blur (relative to the picture) of 1080p, which the scenes were made for. Here it grows with the resolution.
// "Luma_BR_DOFPrefilter" and "Luma_BR_DOFGather" make a near layer and everything behind it, in two levels: fine (half resolution) and wide (a quarter). The final composite puts them together.

// The game's own formula: stored amount around 0.5 -> radius
float DOFRadius(float amount)
{
	return 1.0 / (max(1.0 - 2.0 * abs(amount - 0.5), 0.0) + 0.00001) - 1.0;
}

// -1 near, 0 in focus, 1 far. "In focus" is stored as 127 / 255, which is a radius of 0.004
float DOFSide(float amount)
{
	return DOFRadius(amount) < 0.01 ? 0.0 : (amount < 0.5 ? -1.0 : 1.0);
}

// Spread of the blur (variance per axis, output pixels squared). "scale" is the height of the picture relative to 1080, times the setting.
// Measured on an exact replica of the game's passes: 14.67 from a radius of 4, then rising to 48.4 at 11. Below 4 the game mixes "radius / 4" of it over the sharp picture: the same average spread,
// but starting gently, so eyes and faces just out of focus keep their detail, like they do under the game's haze.
// Above 11 the game's filter can't get wider, although the artists' radius goes on (it is linear in 1 / distance like a real lens, up to 30 and more on things right in front of the camera).
// Here the blur grows on, at a slower rate.
float DOFVariance(float radius, float scale)
{
	const float t = saturate((radius - 5.4) / 5.6), share = saturate(radius * 0.25), start = saturate(share / 0.6);
	return share * start * start * (3.0 - 2.0 * start) * lerp(48.4, 14.67, pow(1.0 - t, 2.3)) * pow(max(radius / 11.0, 1.0), 1.5) * scale * scale;
}

// What a blur of this spread is made of: x fine level (half resolution), y wide (a quarter), z broad (an eighth), the rest is the sharp picture
static const float DOFFineStart = 4.0, DOFFineEnd = 12.4, DOFWideStart = 30.0, DOFWideEnd = 130.0, DOFBroadStart = 198.0;
float3 DOFLevels(float variance)
{
	const float wide = saturate((variance - DOFFineEnd) / (DOFWideStart - DOFFineEnd)), broad = saturate((variance - DOFWideEnd) / (DOFBroadStart - DOFWideEnd));
	return float3(saturate(variance / DOFFineStart) * (1.0 - wide), wide * (1.0 - broad), broad);
}

// Radius of the kernel 1 - d^2 / R^2 in pixels of the level, for that spread. The constants are what the way down and up again adds by itself
float DOFFineRadius(float variance)
{
	return sqrt(1.5 * (clamp(variance, DOFFineStart, DOFFineEnd) - 1.9)); // 1.77 to 3.97
}
float DOFWideRadius(float variance)
{
	return min(sqrt(6.0 * ((max(variance, DOFWideStart) - 7.6) / 16.0 - 0.3)), 8.35); // From 2.57
}
float DOFBroadRadius(float variance)
{
	return min(sqrt(6.0 * ((max(variance, DOFWideEnd) - 30.4) / 64.0 - 0.3)), 8.35); // From 2.74. The limit is a blur of 67 pixels
}

// The three levels put together. The near layers are premultiplied, with opacity in alpha.
// behind: what the level is made of around here, and in alpha how much of it has to come from the next wider level. That share is the same on both sides of an edge between
// a little and a lot of blur (leaves in front of the sky). With the pixel's own share, there were bright rims along such edges.
// Alpha of the last one is the scale: more than 0 if the layers are there at all
struct DOFLayers
{
	float4 near_blur;
	float3 behind;
	float scale;
};
DOFLayers DOFCombine(float4 near_fine, float4 behind_fine, float4 near_wide, float4 behind_wide, float4 near_broad, float4 behind_broad)
{
	DOFLayers layers;
	layers.near_blur = near_fine + near_wide + near_broad;
	layers.near_blur /= max(layers.near_blur.a, 1.0);
	layers.behind = behind_fine.rgb + behind_fine.a * (behind_wide.rgb + behind_wide.a * behind_broad.rgb);
	layers.scale = behind_broad.a;
	return layers;
}

// scene: sharp picture after FXAA and exposure
float3 DOFComposite(float3 scene, float amount, DOFLayers layers)
{
	const float side = DOFSide(amount);
	const float mix = side == 0.0 ? 0.0 : dot(DOFLevels(DOFVariance(DOFRadius(amount), layers.scale)), 1.0);
	if (side < 0.0)
	{
		// A pixel in the near field blends from sharp scene to blurred near-over-behind by its own blur "mix".
		// When a more strongly blurred foreground object spreads over a less-blurred near pixel (layers.near_blur.a > mix),
		// its near blur must still cover "scene" cleanly rather than snapping back to sharp scene — continuous with side >= 0 as mix -> 0.
		const float eff_mix = max(mix, layers.near_blur.a);
		return scene * (1.0 - eff_mix) + layers.behind * (eff_mix - layers.near_blur.a) + layers.near_blur.rgb;
	}
	// In focus or far: the near layer spreads over it
	return lerp(scene, layers.behind, mix) * (1.0 - layers.near_blur.a) + layers.near_blur.rgb;
}

// Mist and other effects are added after the depth of field, cut off sharply by whatever stands in front of them. That leaves the sharp outline of every leaf on top of the blurred one.
// "slope" says how the effects layer follows the amount of blur around here (Luma_BR_DOFEffects): only that part gets blurred like the picture itself, so sparks and orbs stay as crisp as they are.
// guide_*: the amount of blur, blurred by the same passes as the picture. x near (premultiplied), y behind
float4 DOFEffects(float4 effects, float amount, float4 slope, DOFLayers layers, float2 guide_fine, float2 guide_wide, float2 guide_broad, float behind_fine_next, float behind_wide_next, float near_alpha_sum)
{
	DOFLayers guide;
	guide.near_blur = float4((guide_fine.x + guide_wide.x + guide_broad.x).xxx / max(near_alpha_sum, 1.0), layers.near_blur.a);
	guide.behind = guide_fine.y + behind_fine_next * (guide_wide.y + behind_wide_next * guide_broad.y);
	guide.scale = layers.scale;
	const float change = DOFComposite(amount, amount, guide).x - amount;
	const float4 result = effects + slope * change;
	return float4(max(result.rgb, 0.0), saturate(result.a));
}
