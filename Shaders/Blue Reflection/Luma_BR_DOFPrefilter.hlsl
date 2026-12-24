#include "Includes/DepthOfField.hlsl"

// Full-res DoF prefilter & effects downsampling.
//   FUSED_MODE == 1: Fused Fine (1/2, SIZE=2) + Wide (1/4, SIZE=4) prefilter in 1 pass (8 UAVs, 1x Merge read).
//   FUSED_MODE == 2: Fused Broad (1/8, SIZE=8) + EffectsSmall/AmountSmall (1/8) + EffectsQuarter (1/4) in 1 pass (7 UAVs, 1x Merge + 1x Effects read).
//   Otherwise: Standalone single-level prefilter (SIZE = 2, 4, or 8).

Texture2D<float4> Merge : register(t0);     // smplDOFMerge: linear scene before exposure, amount of blur in alpha (output of 0xA13896DC)
Texture2D<float> AdaptedLum : register(t1); // smplAdaptedLumCur, 1x1 exposure

cbuffer Settings : register(b0)
{
	float Scale; // See "DOFVariance"
}

static const float MaxValue = 65000.0; // 16 bit float, and no NaN: the blur would spread it

#if defined(FUSED_MODE) && FUSED_MODE == 1

RWTexture2D<float4> FineNear : register(u0);
RWTexture2D<float4> FineBehind : register(u1);
RWTexture2D<float4> FineRadii : register(u2);
RWTexture2D<float2> FineGuide : register(u3);
RWTexture2D<float4> WideNear : register(u4);
RWTexture2D<float4> WideBehind : register(u5);
RWTexture2D<float4> WideRadii : register(u6);
RWTexture2D<float2> WideGuide : register(u7);

groupshared float4 gsWideNear[64];
groupshared float4 gsWideBehind[64];
groupshared float4 gsWideRadii[64];
groupshared float3 gsWideGuideCov[64]; // xy = guide, z = behind_coverage

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint gidx : SV_GroupIndex)
{
	uint2 size, fineSize, wideSize;
	Merge.GetDimensions(size.x, size.y);
	FineNear.GetDimensions(fineSize.x, fineSize.y);
	WideNear.GetDimensions(wideSize.x, wideSize.y);

	const float exposure = AdaptedLum.Load(int3(0, 0, 0));

	float4 fNear = 0.0, fBehind = 0.0, fRadii = 0.0;
	float fCov = 0.0;
	float2 fGuide = 0.0;

	float4 wNear = 0.0, wBehind = 0.0, wRadii = 0.0;
	float wCov = 0.0;
	float2 wGuide = 0.0;

	[unroll] for (uint i = 0u; i < 4u; i++)
	{
		const float4 merge = Merge.Load(int3(min(id.xy * 2u + uint2(i & 1u, i >> 1u), size - 1u), 0));
		const float3 scene = min(max(merge.rgb * exposure, 0.0), MaxValue);
		const float rawRadius = DOFRadius(merge.a);
		const float side = rawRadius < 0.01 ? 0.0 : (merge.a < 0.5 ? -1.0 : 1.0);

		if (side == 0.0)
		{
			const float4 behindTerm = float4(scene, 1.0) * 0.01;
			const float guideTerm = merge.a * 0.01;
			fBehind += behindTerm;
			fGuide.y += guideTerm;
			fCov += 1.0;

			wBehind += behindTerm;
			wGuide.y += guideTerm;
			wCov += 1.0;
		}
		else
		{
			const float variance = DOFVariance(rawRadius, Scale);
			const float3 levels = DOFLevels(variance);
			const float all = dot(levels, 1.0);
			const float near_all = side < 0.0 ? all : 0.0;
			const float behind_one = 1.0 - near_all;

			// Fine (SIZE == 2)
			{
				const float radius = DOFFineRadius(variance);
				const float level = levels.x, level_and_wider = all, wider = levels.y + levels.z;
				const float near_level = side < 0.0 ? level : 0.0;
				const float far_level = side > 0.0 ? level_and_wider : 0.0;
				const float next = side > 0.0 ? wider : 0.0;
				fNear += float4(scene, 1.0) * near_level;
				const float behind_weight = behind_one * (far_level + 0.01);
				fBehind += float4(scene * (1.0 - next), 1.0) * behind_weight;
				fGuide += merge.a * float2(near_level, (1.0 - next) * behind_weight);
				fCov += behind_one;
				fRadii += float4(float2(near_level, far_level) * radius, far_level, next * behind_weight);
			}

			// Wide (SIZE == 4)
			{
				const float radius = DOFWideRadius(variance);
				const float level = levels.y, level_and_wider = levels.y + levels.z;
				const float wider = levels.z / max(level_and_wider, 0.0001);
				const float near_level = side < 0.0 ? level : 0.0;
				const float far_level = side > 0.0 ? level_and_wider : 0.0;
				const float next = side > 0.0 ? wider : 0.0;
				wNear += float4(scene, 1.0) * near_level;
				const float behind_weight = behind_one * (far_level + 0.01);
				wBehind += float4(scene * (1.0 - next), 1.0) * behind_weight;
				wGuide += merge.a * float2(near_level, (1.0 - next) * behind_weight);
				wCov += behind_one;
				wRadii += float4(float2(near_level, far_level) * radius, far_level, next * behind_weight);
			}
		}
	}

	if (all(id.xy < fineSize))
	{
		const float share = 0.25;
		FineNear[id.xy] = fNear * share;
		const float behind_scale = fCov * share / max(fBehind.a, 0.000001);
		FineBehind[id.xy] = fBehind * behind_scale;
		FineRadii[id.xy] = float4(fRadii.rgb * share, fRadii.a * behind_scale);
		FineGuide[id.xy] = fGuide * float2(share, behind_scale);
	}

	gsWideNear[gidx] = wNear;
	gsWideBehind[gidx] = wBehind;
	gsWideRadii[gidx] = wRadii;
	gsWideGuideCov[gidx] = float3(wGuide, wCov);
	GroupMemoryBarrierWithGroupSync();

	if (((gtid.x & 1u) == 0u) && ((gtid.y & 1u) == 0u))
	{
		const uint2 wideCoord = id.xy >> 1u;
		if (all(wideCoord < wideSize))
		{
			const uint i1 = gidx + 1u;
			const uint i2 = gidx + 8u;
			const uint i3 = gidx + 9u;
			const float4 sumNear = wNear + gsWideNear[i1] + gsWideNear[i2] + gsWideNear[i3];
			const float4 sumBehind = wBehind + gsWideBehind[i1] + gsWideBehind[i2] + gsWideBehind[i3];
			const float4 sumRadii = wRadii + gsWideRadii[i1] + gsWideRadii[i2] + gsWideRadii[i3];
			const float3 sumGC = float3(wGuide, wCov) + gsWideGuideCov[i1] + gsWideGuideCov[i2] + gsWideGuideCov[i3];

			const float share = 1.0 / 16.0;
			WideNear[wideCoord] = sumNear * share;
			const float behind_scale = sumGC.z * share / max(sumBehind.a, 0.000001);
			WideBehind[wideCoord] = sumBehind * behind_scale;
			WideRadii[wideCoord] = float4(sumRadii.rgb * share, sumRadii.a * behind_scale);
			WideGuide[wideCoord] = sumGC.xy * float2(share, behind_scale);
		}
	}
}

#elif defined(FUSED_MODE) && FUSED_MODE == 2

Texture2D<float4> Effects : register(t2);
RWTexture2D<float4> BroadNear : register(u0);
RWTexture2D<float4> BroadBehind : register(u1);
RWTexture2D<float4> BroadRadii : register(u2);
RWTexture2D<float2> BroadGuide : register(u3);
RWTexture2D<float4> EffectsSmall : register(u4);
RWTexture2D<float2> AmountSmall : register(u5);
RWTexture2D<float4> EffectsQuarter : register(u6);

groupshared float4 gsBroadNear[64];
groupshared float4 gsBroadBehind[64];
groupshared float3 gsBroadRadii[64];     // .rgb only (Broad next == 0 so .a == 0)
groupshared float3 gsBroadGuideCov[64];  // xy = guide, z = behind_coverage
groupshared float4 gsFxSum[64];
groupshared float2 gsFxAmt[64];
groupshared float4 gsQbSum[64];
groupshared float gsQbW[64];

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint gidx : SV_GroupIndex)
{
	uint2 size, fxSize, broadSize, fxQSize;
	Merge.GetDimensions(size.x, size.y);
	Effects.GetDimensions(fxSize.x, fxSize.y);
	BroadNear.GetDimensions(broadSize.x, broadSize.y);
	EffectsQuarter.GetDimensions(fxQSize.x, fxQSize.y);

	const float exposure = AdaptedLum.Load(int3(0, 0, 0));

	float4 bNear = 0.0, bBehind = 0.0;
	float3 bRadii = 0.0;
	float bCov = 0.0;
	float2 bGuide = 0.0;

	float4 fxSum = 0.0;
	float2 fxAmt = 0.0;

	float4 qbSum = 0.0;
	float qbW = 0.0;

	[unroll] for (uint i = 0u; i < 4u; i++)
	{
		const uint2 xy = min(id.xy * 2u + uint2(i & 1u, i >> 1u), size - 1u);
		const float4 merge = Merge.Load(int3(xy, 0));
		const float4 fxRaw = Effects.Load(int3(min(xy, fxSize - 1u), 0));
		const float3 scene = min(max(merge.rgb * exposure, 0.0), MaxValue);
		const float rawRadius = DOFRadius(merge.a);
		const float side = rawRadius < 0.01 ? 0.0 : (merge.a < 0.5 ? -1.0 : 1.0);
		const float variance = rawRadius < 0.01 ? 0.0 : DOFVariance(rawRadius, Scale);

		// Broad (SIZE == 8): wider == 0 so next == 0
		if (side == 0.0)
		{
			bBehind += float4(scene, 1.0) * 0.01;
			bGuide.y += merge.a * 0.01;
			bCov += 1.0;
		}
		else
		{
			const float3 levels = DOFLevels(variance);
			const float all = dot(levels, 1.0);
			const float near_all = side < 0.0 ? all : 0.0;
			const float behind_one = 1.0 - near_all;
			const float radius = DOFBroadRadius(variance);
			const float level = levels.z;
			const float near_level = side < 0.0 ? level : 0.0;
			const float far_level = side > 0.0 ? level : 0.0;
			bNear += float4(scene, 1.0) * near_level;
			const float behind_weight = behind_one * (far_level + 0.01);
			bBehind += float4(scene, 1.0) * behind_weight;
			bGuide += merge.a * float2(near_level, behind_weight);
			bCov += behind_one;
			bRadii += float3(float2(near_level, far_level) * radius, far_level);
		}

		// Effects average (1/8 res, matches Luma_BR_DOFEffects STEP=0)
		{
			const float4 fx = float4(min(fxRaw.rgb, 1000.0), saturate(fxRaw.a));
			const float w = 1.0 / (0.02 + dot(max(fx.rgb, 0.0), 1.0 / 3.0) + (1.0 - fx.a));
			fxSum += fx * w;
			fxAmt += float2(merge.a, 1.0) * w;
		}

		// Effects quarter-res downsample (1/4 res, matches Luma_BR_DOFEffectsBlur STEP=0)
		{
			const float w = saturate(variance / 8.0) + 0.05;
			qbSum += float4(clamp(fxRaw.rgb, 0.0, 65000.0), saturate(fxRaw.a)) * w;
			qbW += w;
		}
	}

	gsBroadNear[gidx] = bNear;
	gsBroadBehind[gidx] = bBehind;
	gsBroadRadii[gidx] = bRadii;
	gsBroadGuideCov[gidx] = float3(bGuide, bCov);
	gsFxSum[gidx] = fxSum;
	gsFxAmt[gidx] = fxAmt;
	gsQbSum[gidx] = qbSum;
	gsQbW[gidx] = qbW;
	GroupMemoryBarrierWithGroupSync();

	// Stage 1: 2x2 thread reduction -> quarter-res EffectsQuarter + partial sums for 1/8 Broad/Effects
	if (((gtid.x & 1u) == 0u) && ((gtid.y & 1u) == 0u))
	{
		const uint i1 = gidx + 1u;
		const uint i2 = gidx + 8u;
		const uint i3 = gidx + 9u;

		const uint2 wideCoord = id.xy >> 1u;
		if (fxQSize.x > 0u && all(wideCoord < fxQSize))
		{
			const float4 sumQb = qbSum + gsQbSum[i1] + gsQbSum[i2] + gsQbSum[i3];
			const float sumQbW = qbW + gsQbW[i1] + gsQbW[i2] + gsQbW[i3];
			EffectsQuarter[wideCoord] = sumQb / max(sumQbW, 1e-5);
		}

		bNear = bNear + gsBroadNear[i1] + gsBroadNear[i2] + gsBroadNear[i3];
		bBehind = bBehind + gsBroadBehind[i1] + gsBroadBehind[i2] + gsBroadBehind[i3];
		bRadii = bRadii + gsBroadRadii[i1] + gsBroadRadii[i2] + gsBroadRadii[i3];
		const float3 bGC = float3(bGuide, bCov) + gsBroadGuideCov[i1] + gsBroadGuideCov[i2] + gsBroadGuideCov[i3];
		fxSum = fxSum + gsFxSum[i1] + gsFxSum[i2] + gsFxSum[i3];
		fxAmt = fxAmt + gsFxAmt[i1] + gsFxAmt[i2] + gsFxAmt[i3];

		gsBroadNear[gidx] = bNear;
		gsBroadBehind[gidx] = bBehind;
		gsBroadRadii[gidx] = bRadii;
		gsBroadGuideCov[gidx] = bGC;
		gsFxSum[gidx] = fxSum;
		gsFxAmt[gidx] = fxAmt;
	}
	GroupMemoryBarrierWithGroupSync();

	// Stage 2: 2x2 partial reduction -> eighth-res Broad + EffectsSmall/AmountSmall
	if (((gtid.x & 3u) == 0u) && ((gtid.y & 3u) == 0u))
	{
		const uint2 broadCoord = id.xy >> 2u;
		if (all(broadCoord < broadSize))
		{
			const uint j1 = gidx + 2u;
			const uint j2 = gidx + 16u;
			const uint j3 = gidx + 18u;

			const float4 sumNear = gsBroadNear[gidx] + gsBroadNear[j1] + gsBroadNear[j2] + gsBroadNear[j3];
			const float4 sumBehind = gsBroadBehind[gidx] + gsBroadBehind[j1] + gsBroadBehind[j2] + gsBroadBehind[j3];
			const float3 sumRadii = gsBroadRadii[gidx] + gsBroadRadii[j1] + gsBroadRadii[j2] + gsBroadRadii[j3];
			const float3 sumGC = gsBroadGuideCov[gidx] + gsBroadGuideCov[j1] + gsBroadGuideCov[j2] + gsBroadGuideCov[j3];
			const float4 sumFx = gsFxSum[gidx] + gsFxSum[j1] + gsFxSum[j2] + gsFxSum[j3];
			const float2 sumAmt = gsFxAmt[gidx] + gsFxAmt[j1] + gsFxAmt[j2] + gsFxAmt[j3];

			const float share = 1.0 / 64.0;
			BroadNear[broadCoord] = sumNear * share;
			const float behind_scale = sumGC.z * share / max(sumBehind.a, 0.000001);
			BroadBehind[broadCoord] = sumBehind * behind_scale;
			BroadRadii[broadCoord] = float4(sumRadii * share, 0.0);
			BroadGuide[broadCoord] = sumGC.xy * float2(share, behind_scale);

			EffectsSmall[broadCoord] = sumFx / sumAmt.y;
			AmountSmall[broadCoord] = float2(sumAmt.x / sumAmt.y, sumAmt.y / 64.0);
		}
	}
}

#else

RWTexture2D<float4> NearLayer : register(u0);   // Premultiplied, coverage in alpha
RWTexture2D<float4> BehindLayer : register(u1); // Premultiplied, coverage in alpha. Leaves out the color of what belongs to the next wider level
RWTexture2D<float4> Radii : register(u2);       // Near radius * near coverage, far radius * far coverage, far coverage, coverage that belongs to the next wider level
RWTexture2D<float2> Guide : register(u3);       // The amount of blur itself, as if it was a color: near and behind. For "DOFEffects"

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint2 size;
	Merge.GetDimensions(size.x, size.y);
	const float exposure = AdaptedLum.Load(int3(0, 0, 0));
	float4 near_sum = 0.0, behind_sum = 0.0;
	float4 radii = 0.0;
	float behind_coverage = 0.0;
	float2 guide = 0.0;

	[unroll] for (uint i = 0; i < SIZE * SIZE; i++)
	{
		const float4 merge = Merge.Load(int3(min(id.xy * SIZE + uint2(i % SIZE, i / SIZE), size - 1), 0));
		const float3 scene = min(max(merge.rgb * exposure, 0.0), MaxValue);
		const float rawRadius = DOFRadius(merge.a);
		const float side = rawRadius < 0.01 ? 0.0 : (merge.a < 0.5 ? -1.0 : 1.0);
		if (side == 0.0)
		{
			behind_sum += float4(scene, 1.0) * 0.01;
			guide.y += merge.a * 0.01;
			behind_coverage += 1.0;
			continue;
		}
		const float variance = DOFVariance(rawRadius, Scale);
		const float3 levels = DOFLevels(variance);
		const float all = dot(levels, 1.0), near_all = side < 0.0 ? all : 0.0;
#if SIZE == 2
		const float radius = DOFFineRadius(variance), level = levels.x, level_and_wider = all, wider = levels.y + levels.z;
#elif SIZE == 4
		const float radius = DOFWideRadius(variance), level = levels.y, level_and_wider = levels.y + levels.z, wider = levels.z / max(levels.y + levels.z, 0.0001);
#else
		const float radius = DOFBroadRadius(variance), level = levels.z, level_and_wider = levels.z, wider = 0.0;
#endif
		const float near_level = side < 0.0 ? level : 0.0, far_level = side > 0.0 ? level_and_wider : 0.0, next = side > 0.0 ? wider : 0.0;

		near_sum += float4(scene, 1.0) * near_level;
		// Where a blurred background and something sharp share a pixel, only the background's color counts: it must not pick up the outline of a character
		const float behind_weight = (1.0 - near_all) * (far_level + 0.01);
		behind_sum += float4(scene * (1.0 - next), 1.0) * behind_weight;
		guide += merge.a * float2(near_level, (1.0 - next) * behind_weight);
		behind_coverage += 1.0 - near_all;
		radii += float4(float2(near_level, far_level) * radius, far_level, 0.0);
		radii.a += next * behind_weight;
	}

	const float share = 1.0 / (SIZE * SIZE);
	NearLayer[id.xy] = near_sum * share;
	const float behind_scale = behind_coverage * share / max(behind_sum.a, 0.000001);
	BehindLayer[id.xy] = behind_sum * behind_scale;
	Radii[id.xy] = float4(radii.rgb * share, radii.a * behind_scale);
	Guide[id.xy] = guide * float2(share, behind_scale);
}

#endif
