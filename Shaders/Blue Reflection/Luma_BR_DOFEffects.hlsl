// How the effects layer (mist, glow: smplEffectScene of the final composite) follows the amount of blur around each pixel: the slope of a straight line through the neighbourhood.
// Mist is thinner in front of near things than in front of far ones, so it carries their sharp outline. See "DOFEffects" in "DepthOfField.hlsl".
// Two passes at an eighth of the resolution: STEP 0 averages, STEP 1 finds the slope

#if STEP == 0
Texture2D<float4> Effects : register(t0);
Texture2D<float4> Merge : register(t1); // Amount of blur in alpha
RWTexture2D<float4> EffectsSmall : register(u0);
RWTexture2D<float2> AmountSmall : register(u1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint2 size;
	Merge.GetDimensions(size.x, size.y);
	float4 sum = 0.0;
	float2 amount = 0.0;
	[loop] for (uint i = 0; i < 64; i++)
	{
		const int3 pixel = int3(min(id.xy * 8 + uint2(i % 8, i / 8), size - 1), 0);
		float4 effects = min(Effects.Load(pixel), 1000.0);
		effects.a = saturate(effects.a);
		// Sparks are bright and have nothing to do with the mist: they hardly count
		const float weight = 1.0 / (0.02 + dot(max(effects.rgb, 0.0), 1.0 / 3.0) + (1.0 - effects.a));
		sum += effects * weight;
		amount += float2(Merge.Load(pixel).a, 1.0) * weight;
	}
	EffectsSmall[id.xy] = sum / amount.y;
	AmountSmall[id.xy] = float2(amount.x / amount.y, amount.y / 64.0);
}
#else
Texture2D<float4> EffectsSmall : register(t0);
Texture2D<float2> AmountSmall : register(t1);
RWTexture2D<float4> Slope : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	int2 size;
	AmountSmall.GetDimensions(size.x, size.y);
	if (any(int2(id.xy) >= size)) return;
	const float own_amount = AmountSmall[id.xy].x; // Everything relative to this: the numbers are close to each other
	const float4 own_effects = EffectsSmall[id.xy];
	float4 effects_sum = 0.0, product_sum = 0.0, effects_square_sum = 0.0;
	float amount_sum = 0.0, square_sum = 0.0, weights = 0.0;
	[loop] for (int y = -4; y <= 4; y++)
	{
		[loop] for (int x = -4; x <= 4; x++)
		{
			const int2 tap = clamp(int2(id.xy) + int2(x, y) * 2, 0, size - 1);
			const float2 amount = AmountSmall[tap];
			const float4 effects = EffectsSmall[tap] - own_effects;
			const float weight = amount.y * exp(-dot(float2(x, y), float2(x, y)) / 12.0), d = amount.x - own_amount;
			effects_sum += effects * weight;
			product_sum += effects * d * weight;
			effects_square_sum += effects * effects * weight;
			amount_sum += d * weight;
			square_sum += d * d * weight;
			weights += weight;
		}
	}
	effects_sum /= weights;
	amount_sum /= weights;
	const float4 covariance = product_sum / weights - effects_sum * amount_sum, effects_variance = max(effects_square_sum / weights - effects_sum * effects_sum, 0.0);
	const float variance = max(square_sum / weights - amount_sum * amount_sum, 0.0);
	// How much of the differences between the effects has to do with the amount of blur. A beam of light that just gets brighter to one side has a slope too, but no outline of the things in front of it
	const float follows = dot(covariance * covariance, 1.0) / max(variance * dot(effects_variance, 1.0), 1e-12);
	// The constant makes this fade out where the amount of blur is (nearly) the same everywhere
	Slope[id.xy] = covariance / (variance + 0.00002) * smoothstep(0.3, 0.7, follows);
}
#endif
