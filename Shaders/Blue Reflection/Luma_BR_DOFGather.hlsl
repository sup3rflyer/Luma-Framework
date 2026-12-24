#include "Includes/DepthOfField.hlsl"

// Both blurs at one level. Every pixel within reach is read exactly once, so there is no tap pattern and no noise needed:
// one by one at half resolution (SIZE 2, up to 49 pixels), 4 at a time with bilinear taps at a quarter and an eighth (SIZE 4 and 8, up to 54 taps).
// Supports both smooth realistic optical lens blur (Real World) and rounded 6-bladed hexagonal/circular aperture bokeh (The Common) via BokehStrength / BokehHex.

Texture2D<float4> NearLayer : register(t0);
Texture2D<float4> BehindLayer : register(t1);
Texture2D<float4> Radii : register(t2);
Texture2D<float2> Guide : register(t3);
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> NearBlur : register(u0);   // RGBA16F, premultiplied, opacity in alpha
RWTexture2D<float4> BehindBlur : register(u1); // Alpha: what belongs to the next wider level, or the scale, which also tells the composite that this ran (SIZE 8)
RWTexture2D<float2> GuideBlur : register(u2);

cbuffer Settings : register(b0)
{
	float Scale;         // See "DOFVariance"
	float BokehStrength; // 0 = smooth lens blur, 1 = crisp circular/hex aperture bokeh disc
	float BokehHex;      // 0 = circular aperture, ~0.65 = rounded 6-blade hexagonal iris (Common)
	float Padding;
}

float BokehProfile(float2 offset, float distance2, float radius, bool useBokeh, bool useBokehHex, float bokehScale)
{
	const float invR = 1.0 / radius;
	float result = max(1.0 - distance2 * (invR * invR), 0.0);
	[branch] if (useBokeh)
	{
		const float circ = sqrt(distance2);
		float d = circ;
		[branch] if (useBokehHex)
		{
			// 15-degree rotated 6-blade iris inscribed strictly inside circle radius R so corners never clip MaxRadius
			const float2 p = float2(offset.x * 0.9659258 - offset.y * 0.2588190,
			                        offset.x * 0.2588190 + offset.y * 0.9659258);
			const float ax = abs(p.x);
			const float ay = abs(p.y);
			const float hex = max(ay, 0.5 * ay + 0.8660254 * ax) * 1.1547005;
			d = lerp(circ, hex, BokehHex);
		}
		const float u = d * invR;
		const float aa = clamp(1.35 * invR, 0.12, 0.55);
		const float disc = smoothstep(1.0, 1.0 - aa, u);
		const float rim = 1.0 + 0.18 * smoothstep(0.55, 0.92, u) * disc;
		const float aperture = disc * rim * bokehScale;
		result = lerp(result, aperture, BokehStrength);
	}
	return result;
}

groupshared uint gsTileFlags; // 4-byte tile classification: bit 0 = hasNear, bit 1 = hasFar / near-hole fill needed

#if SIZE == 2
static const float MaxRadius = 3.97, MinRadius = 1.77; // DOFFineRadius
static const float KernelSum = 1.5708; // Sum of (1 - d^2 / R^2) / R^2 over the taps: pi / 2 for single pixels
// Pre-filtered integer offsets in [-3..3]^2 with x*x + y*y < MaxRadius^2 (15.7609): 45 taps
static const int2 kOffsets2[45] =
{
	int2(-2, -3), int2(-1, -3), int2( 0, -3), int2( 1, -3), int2( 2, -3),
	int2(-3, -2), int2(-2, -2), int2(-1, -2), int2( 0, -2), int2( 1, -2), int2( 2, -2), int2( 3, -2),
	int2(-3, -1), int2(-2, -1), int2(-1, -1), int2( 0, -1), int2( 1, -1), int2( 2, -1), int2( 3, -1),
	int2(-3,  0), int2(-2,  0), int2(-1,  0), int2( 0,  0), int2( 1,  0), int2( 2,  0), int2( 3,  0),
	int2(-3,  1), int2(-2,  1), int2(-1,  1), int2( 0,  1), int2( 1,  1), int2( 2,  1), int2( 3,  1),
	int2(-3,  2), int2(-2,  2), int2(-1,  2), int2( 0,  2), int2( 1,  2), int2( 2,  2), int2( 3,  2),
	int2(-2,  3), int2(-1,  3), int2( 0,  3), int2( 1,  3), int2( 2,  3)
};
#else
static const float MaxRadius = 8.36, MinRadius = 2.56; // DOFWideRadius, DOFBroadRadius
static const float KernelSum = 0.3927; // pi / 8 for taps that stand for 4 pixels
// Pre-filtered bilinear offsets float2(x, y) * 2.0 + 0.5 for x, y in [-5..4] with dot(o, o) < MaxRadius^2 (69.8896): 54 taps
static const float2 kOffsetsWide[54] =
{
	float2(-3.5, -7.5), float2(-1.5, -7.5), float2( 0.5, -7.5), float2( 2.5, -7.5),
	float2(-5.5, -5.5), float2(-3.5, -5.5), float2(-1.5, -5.5), float2( 0.5, -5.5), float2( 2.5, -5.5), float2( 4.5, -5.5),
	float2(-7.5, -3.5), float2(-5.5, -3.5), float2(-3.5, -3.5), float2(-1.5, -3.5), float2( 0.5, -3.5), float2( 2.5, -3.5), float2( 4.5, -3.5), float2( 6.5, -3.5),
	float2(-7.5, -1.5), float2(-5.5, -1.5), float2(-3.5, -1.5), float2(-1.5, -1.5), float2( 0.5, -1.5), float2( 2.5, -1.5), float2( 4.5, -1.5), float2( 6.5, -1.5),
	float2(-7.5,  0.5), float2(-5.5,  0.5), float2(-3.5,  0.5), float2(-1.5,  0.5), float2( 0.5,  0.5), float2( 2.5,  0.5), float2( 4.5,  0.5), float2( 6.5,  0.5),
	float2(-7.5,  2.5), float2(-5.5,  2.5), float2(-3.5,  2.5), float2(-1.5,  2.5), float2( 0.5,  2.5), float2( 2.5,  2.5), float2( 4.5,  2.5), float2( 6.5,  2.5),
	float2(-5.5,  4.5), float2(-3.5,  4.5), float2(-1.5,  4.5), float2( 0.5,  4.5), float2( 2.5,  4.5), float2( 4.5,  4.5), float2( 6.5,  4.5),
	float2(-3.5,  6.5), float2(-1.5,  6.5), float2( 0.5,  6.5), float2( 2.5,  6.5), float2( 4.5,  6.5)
};
#endif
static const float Epsilon = SIZE == 8 ? 0.0000001 : 0.00001;
static const float Last_Resort = 0.00001; // And where there is nothing else at all, the near layer itself. Black would darken it, because its opacity is not exactly 1
static const float Fill = 0.002; // Lets sharp pixels fill holes behind the near layer, but only where no blurred background is in reach

#if SIZE == 2
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
	uint2 uSize;
	NearLayer.GetDimensions(uSize.x, uSize.y);
	const int2 maxCoord = int2(uSize) - 1;

	if (groupIndex == 0u)
		gsTileFlags = 0u;
	GroupMemoryBarrierWithGroupSync();

	// Classify the 14x14 apron loading ONLY Radii and BehindLayer.a (zero groupshared arrays -> full occupancy!)
	const int2 tileOrigin = int2(groupId.xy) * 8 - 3;
	uint localFlags = 0u;
	for (uint idx = groupIndex; idx < 196u; idx += 64u)
	{
		const uint localY = idx / 14u;
		const uint localX = idx - localY * 14u;
		const int3 coord = int3(clamp(tileOrigin + int2(localX, localY), 0, maxCoord), 0);
		const float4 radii = Radii.Load(coord);
		const float behind_a = BehindLayer.Load(coord).a;

		if (radii.r > 0.0001)
			localFlags |= 1u;
		if (radii.g > 0.0001 || radii.b > 0.0001 || radii.a > 0.0001 || behind_a < 0.999)
			localFlags |= 2u;
	}
	if (localFlags != 0u)
		InterlockedOr(gsTileFlags, localFlags);
	GroupMemoryBarrierWithGroupSync();

	if (any(id.xy >= uSize))
		return;

	const uint tileFlags = gsTileFlags;

	// Fast path: entire 14x14 tile is 100% in focus
	[branch] if (tileFlags == 0u)
	{
		const float4 own_behind = BehindLayer.Load(int3(id.xy, 0));
		NearBlur[id.xy] = 0.0;
		GuideBlur[id.xy] = float2(0.0, Guide.Load(int3(id.xy, 0)).y);
		BehindBlur[id.xy] = float4(own_behind.rgb / max(own_behind.a, 0.00001), 0.0);
		return;
	}

	const bool hasNearTile = (tileFlags & 1u) != 0u;
	const bool useBokeh = BokehStrength > 0.001;
	const bool useBokehHex = BokehHex > 0.001;
	const float bokehScale = lerp(0.52, 0.59, BokehHex);

	const float4 own = Radii.Load(int3(id.xy, 0));
	const bool is_far = own.b >= 0.5;
	const float own_radius = own.g / max(own.b, 0.0001);

	float own_near = 0.0;
	[branch] if (hasNearTile)
		own_near = NearLayer.Load(int3(id.xy, 0)).a;
	const bool has_own_near = own_near > 0.01;
	const float own_near_radius = has_own_near ? max(own.r / own_near, MinRadius) : MaxRadius;
	const float own_near_r2 = own_near_radius * own_near_radius;
	const float inv_own_near_r2 = 1.0 / own_near_r2;

	float4 near_sum = 0.0, behind_sum = 0.0;
	float own_sum = 0.0, next_sum = 0.0;
	float2 guide_sum = 0.0;
	[loop] for (uint tapIdx = 0u; tapIdx < 45u; tapIdx++)
	{
		const int2 ioff = kOffsets2[tapIdx];
		const float2 offset = float2(ioff);
		const float distance2 = dot(offset, offset);
		const int3 tapCoord = int3(clamp(int2(id.xy) + ioff, 0, maxCoord), 0);
		const float4 behind_tap = BehindLayer.Load(tapCoord);
		const float4 radii = Radii.Load(tapCoord);
		const float2 guide = Guide.Load(tapCoord);

		// Near: every pixel spreads by its own radius, over whatever is there
		float near_weight = 0.0;
		[branch] if (hasNearTile)
		{
			const float4 near_tap = NearLayer.Load(tapCoord);
			if (near_tap.a > 0.0001)
			{
				const float near_radius = clamp(radii.r / near_tap.a, MinRadius, MaxRadius);
				const float near_r2 = near_radius * near_radius;
				if (distance2 < near_r2)
				{
					near_weight = BokehProfile(offset, distance2, near_radius, useBokeh, useBokehHex, bokehScale) / near_r2;
					near_sum += near_tap * near_weight;
				}
			}
			if (has_own_near && distance2 < own_near_r2)
				own_sum += BokehProfile(offset, distance2, own_near_radius, useBokeh, useBokehHex, bokehScale) * inv_own_near_r2;
		}

		// Behind: far pixels by their own radius, but never by more than the radius here, so that they do not spill over nearer things
		float weight = Fill / ((1.0 + distance2) * (1.0 + distance2));
		if (radii.b > 0.0001)
		{
			float far_radius = clamp(radii.g / radii.b, MinRadius, MaxRadius);
			if (is_far) far_radius = min(far_radius, max(own_radius, MinRadius));
			if (distance2 < far_radius * far_radius)
			{
				const float far_profile = BokehProfile(offset, distance2, far_radius, useBokeh, useBokehHex, bokehScale);
				weight += far_profile * radii.b / max(behind_tap.a, 0.0001);
				[branch] if (useBokeh)
				{
					if (far_profile > 0.0)
					{
						const float3 tap_rgb = behind_tap.rgb / max(behind_tap.a, 0.0001);
						const float tap_luma = dot(tap_rgb, float3(0.2126, 0.7152, 0.0722));
						weight *= 1.0 + BokehStrength * 0.65 * saturate((tap_luma - 0.75) * 0.45);
					}
				}
			}
		}
		behind_sum += behind_tap * weight;
		next_sum += radii.a * weight;
		guide_sum += guide * float2(near_weight, weight);
	}

	// Small kernels only have a few taps, so their sum is up to 7% off. Inside a near object that would let the background through
	const float kernel_sum = has_own_near ? own_sum : KernelSum;
	NearBlur[id.xy] = near_sum / max(near_sum.a, kernel_sum);
	GuideBlur[id.xy] = guide_sum / float2(max(near_sum.a, kernel_sum), behind_sum.a + Epsilon);
	BehindBlur[id.xy] = (float4(behind_sum.rgb, next_sum) + float2(0.0, 0.00001).xxxy) / (behind_sum.a + 0.00001); // Without any background in reach, all of it comes from the next wider level, which reaches further
}
#else
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 groupId : SV_GroupID, uint groupIndex : SV_GroupIndex)
{
	uint2 uSize;
	NearLayer.GetDimensions(uSize.x, uSize.y);
	const float2 size = max(float2(uSize), 1.0);
	const float2 invSize = 1.0 / size;

	if (groupIndex == 0u)
		gsTileFlags = 0u;
	GroupMemoryBarrierWithGroupSync();

	// Classify the 27x27 footprint via 14x14 stride-2 bilinear midpoint samples (exact 0.25 weight per texel across [-10..+17])
	const int2 tileOrigin = int2(groupId.xy) * 8 - 10;
	uint localFlags = 0u;
	for (uint idx = groupIndex; idx < 196u; idx += 64u)
	{
		const uint localY = idx / 14u;
		const uint localX = idx - localY * 14u;
		const float2 sampleUV = (float2(tileOrigin) + float2(localX, localY) * 2.0 + 1.0) * invSize;
		const float4 radii = Radii.SampleLevel(LinearClamp, sampleUV, 0);
		const float behind_a = BehindLayer.SampleLevel(LinearClamp, sampleUV, 0).a;

		if (radii.r > 1e-5)
			localFlags |= 1u;
		if (radii.g > 1e-5 || radii.b > 1e-5 || radii.a > 1e-5 || behind_a < 0.9999)
			localFlags |= 2u;
	}
	if (localFlags != 0u)
		InterlockedOr(gsTileFlags, localFlags);
	GroupMemoryBarrierWithGroupSync();

	if (any(id.xy >= uSize))
		return;

	const uint tileFlags = gsTileFlags;

	// Fast path: entire tile footprint is 100% in focus
	[branch] if (tileFlags == 0u)
	{
		const float4 own_behind = BehindLayer.Load(int3(id.xy, 0));
		NearBlur[id.xy] = 0.0;
		GuideBlur[id.xy] = float2(0.0, Guide.Load(int3(id.xy, 0)).y);
		BehindBlur[id.xy] = float4(own_behind.rgb / max(own_behind.a, 0.00001), SIZE == 8 ? Scale : 0.0);
		return;
	}

	const bool hasNearTile = (tileFlags & 1u) != 0u;
	const bool useBokeh = BokehStrength > 0.001;
	const bool useBokehHex = BokehHex > 0.001;
	const float bokehScale = lerp(0.52, 0.59, BokehHex);

	const float2 uv = (id.xy + 0.5) * invSize;
	const float4 own = Radii.Load(int3(id.xy, 0));
	const bool is_far = own.b >= 0.5;
	const float own_radius = own.g / max(own.b, 0.0001);

	float own_near = 0.0;
	[branch] if (hasNearTile)
		own_near = NearLayer.Load(int3(id.xy, 0)).a;
	const bool has_own_near = own_near > 0.01;
	const float own_near_radius = has_own_near ? max(own.r / own_near, MinRadius) : MaxRadius;
	const float own_near_r2 = own_near_radius * own_near_radius;
	const float inv_own_near_r2 = 1.0 / own_near_r2;

	float4 near_sum = 0.0, behind_sum = 0.0;
	float own_sum = 0.0, next_sum = 0.0;
	float2 guide_sum = 0.0;
	[loop] for (uint tapIdx = 0u; tapIdx < 54u; tapIdx++)
	{
		const float2 offset = kOffsetsWide[tapIdx];
		const float distance2 = dot(offset, offset);
		const float2 tap = uv + offset * invSize;
		const float4 behind_tap = BehindLayer.SampleLevel(LinearClamp, tap, 0);
		const float4 radii = Radii.SampleLevel(LinearClamp, tap, 0);
		const float2 guide = Guide.SampleLevel(LinearClamp, tap, 0);

		// Near: every pixel spreads by its own radius, over whatever is there
		float near_weight = 0.0;
		[branch] if (hasNearTile)
		{
			const float4 near_tap = NearLayer.SampleLevel(LinearClamp, tap, 0);
			if (near_tap.a > 0.0001)
			{
				const float near_radius = clamp(radii.r / near_tap.a, MinRadius, MaxRadius);
				const float near_r2 = near_radius * near_radius;
				if (distance2 < near_r2)
				{
					near_weight = BokehProfile(offset, distance2, near_radius, useBokeh, useBokehHex, bokehScale) / near_r2;
					near_sum += near_tap * near_weight;
				}
			}
			if (has_own_near && distance2 < own_near_r2)
				own_sum += BokehProfile(offset, distance2, own_near_radius, useBokeh, useBokehHex, bokehScale) * inv_own_near_r2;
#if SIZE == 8
			behind_sum += near_tap * Last_Resort;
			guide_sum.y += guide.x * Last_Resort;
#endif
		}

		// Behind: far pixels by their own radius, but never by more than the radius here, so that they do not spill over nearer things
		float weight = Fill / ((1.0 + distance2) * (1.0 + distance2));
		if (radii.b > 0.0001)
		{
			float far_radius = clamp(radii.g / radii.b, MinRadius, MaxRadius);
			if (is_far) far_radius = min(far_radius, max(own_radius, MinRadius));
			if (distance2 < far_radius * far_radius)
			{
				const float far_profile = BokehProfile(offset, distance2, far_radius, useBokeh, useBokehHex, bokehScale);
				weight += far_profile * radii.b / max(behind_tap.a, 0.0001);
				[branch] if (useBokeh)
				{
					if (far_profile > 0.0)
					{
						const float3 tap_rgb = behind_tap.rgb / max(behind_tap.a, 0.0001);
						const float tap_luma = dot(tap_rgb, float3(0.2126, 0.7152, 0.0722));
						weight *= 1.0 + BokehStrength * 0.65 * saturate((tap_luma - 0.75) * 0.45);
					}
				}
			}
		}
		behind_sum += behind_tap * weight;
		next_sum += radii.a * weight;
		guide_sum += guide * float2(near_weight, weight);
	}

	// Small kernels only have a few taps, so their sum is up to 7% off. Inside a near object that would let the background through
	const float kernel_sum = has_own_near ? own_sum : KernelSum;
	NearBlur[id.xy] = near_sum / max(near_sum.a, kernel_sum);
	GuideBlur[id.xy] = guide_sum / float2(max(near_sum.a, kernel_sum), behind_sum.a + Epsilon);
#if SIZE == 8
	BehindBlur[id.xy] = float4(behind_sum.rgb / (behind_sum.a + Epsilon), Scale);
#else
	BehindBlur[id.xy] = (float4(behind_sum.rgb, next_sum) + float2(0.0, 0.00001).xxxy) / (behind_sum.a + 0.00001); // Without any background in reach, all of it comes from the next wider level, which reaches further
#endif
}
#endif
