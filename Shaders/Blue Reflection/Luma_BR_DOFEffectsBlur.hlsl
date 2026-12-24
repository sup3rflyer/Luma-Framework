#include "Includes/DepthOfField.hlsl"

// Quarter-resolution Depth-of-Field blur for the post-DoF effects layer (sparkles, mist, orbs, textures in composite t8).
// Prevents out-of-focus particles and overlays from lying razor-sharp on top of blurred backgrounds while keeping
// in-focus effects (such as glowing fragments) completely crisp.
//   STEP == 0: Downsamples effects (t0) to quarter-res, weighted by scene CoC (t1 = merge) so sharp foreground pixels don't leak into far blur.
//   STEP == 1: Gathers blurred effects using the quarter-res DoF Radii texture (t1 = levels[1].Radii), matching the scene bokeh radius.

#if STEP == 0

Texture2D<float4> Effects : register(t0);
Texture2D<float4> Merge : register(t1);
RWTexture2D<float4> EffectsQuarter : register(u0);

cbuffer Settings : register(b0)
{
	float Scale;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint2 size, fxSize, outSize;
	Merge.GetDimensions(size.x, size.y);
	Effects.GetDimensions(fxSize.x, fxSize.y);
	EffectsQuarter.GetDimensions(outSize.x, outSize.y);
	if (any(id.xy >= outSize))
		return;
	float4 sum = 0.0;
	float wSum = 0.0;

	[unroll]
	for (uint i = 0; i < 16; i++)
	{
		const uint2 xy = min(id.xy * 4 + uint2(i & 3u, i >> 2u), size - 1);
		const int3 fxPix = int3(min(xy, fxSize - 1), 0);
		const float4 fx = Effects.Load(fxPix);
		const float amount = Merge.Load(int3(xy, 0)).a;
		const float var = DOFVariance(DOFRadius(amount), Scale);
		// Weight out-of-focus pixels strongly so sharp foreground edges don't contaminate background particles
		const float w = saturate(var / 8.0) + 0.05;
		sum += float4(clamp(fx.rgb, 0.0, 65000.0), saturate(fx.a)) * w;
		wSum += w;
	}
	EffectsQuarter[id.xy] = sum / max(wSum, 1e-5);
}

#else

Texture2D<float4> EffectsQuarter : register(t0);
Texture2D<float4> Radii : register(t1); // Quarter-res levels[1] Radii (r=nearR*cov, g=farR*cov, b=farCov, a=next)
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> EffectsBlurred : register(u0);

static const float MaxRadius = 8.35;
static const float MinRadius = 1.5;

groupshared uint gsTileActive;

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex)
{
	uint2 uSize;
	EffectsQuarter.GetDimensions(uSize.x, uSize.y);
	const bool inBounds = all(id.xy < uSize);

	if (groupIndex == 0u)
		gsTileActive = 0u;
	GroupMemoryBarrierWithGroupSync();

	const float4 own = inBounds ? Radii.Load(int3(id.xy, 0)) : 0.0;
	const float ownFarR = own.b > 0.01 ? (own.g / own.b) : 0.0;
	const float ownNearR = own.r;
	const float targetR = clamp(max(ownFarR, ownNearR), MinRadius, MaxRadius);

	if (inBounds && targetR > MinRadius)
		InterlockedOr(gsTileActive, 1u);
	GroupMemoryBarrierWithGroupSync();

	if (!inBounds)
		return;

	const float4 center = EffectsQuarter.Load(int3(id.xy, 0));
	// When targetR <= MinRadius (1.5), every non-center tap has d2 >= 2.25 = effR^2 so its weight is 0 (bit-identical to center)
	[branch] if (gsTileActive == 0u)
	{
		EffectsBlurred[id.xy] = center;
		return;
	}
	if (targetR <= MinRadius)
	{
		EffectsBlurred[id.xy] = center;
		return;
	}

	const float2 size = float2(uSize);
	const float2 uv = (id.xy + 0.5) / size;
	const float targetR2 = targetR * targetR;

	float4 sum = center;
	float wSum = 1.0;

	// Smooth bilinear gather (each bilinear tap spans 2x2 quarter-res texels = up to 32 full-res px radius)
	[unroll]
	for (int y = -3; y <= 3; y++)
	{
		[unroll]
		for (int x = -3; x <= 3; x++)
		{
			if (x == 0 && y == 0)
				continue;
			const float2 offset = float2(x, y) * 1.5;
			const float d2 = dot(offset, offset);
			if (d2 < MaxRadius * MaxRadius && d2 < targetR2)
			{
				const float2 tapUV = uv + offset / size;
				const float4 fx = EffectsQuarter.SampleLevel(LinearClamp, tapUV, 0);
				const float4 rad = Radii.SampleLevel(LinearClamp, tapUV, 0);
				const float tapFarR = rad.b > 0.01 ? (rad.g / rad.b) : 0.0;
				const float tapR = clamp(max(tapFarR, rad.r), MinRadius, MaxRadius);
				// Prevent sharp foreground effects from bleeding into far blurred background
				const float effR = (own.b >= 0.5) ? min(tapR, targetR) : targetR;
				const float w = max(1.0 - d2 / (effR * effR), 0.0);
				sum += fx * w;
				wSum += w;
			}
		}
	}

	EffectsBlurred[id.xy] = wSum > 1e-5 ? (sum / wSum) : center;
}

#endif
