// Replaces the game's Screen-Space Reflection (SSR) chain:
//   SSR_PASS == 0 -> 0x30BF4818 (package "rlr": screen-space ray march)
//   SSR_PASS == 1 -> 0x82B7A1AA (package "rlr": confidence-weighted smooth mip downsample)
//   SSR_PASS == 2 -> 0x04C34C60 (package "mrlr": cubemap + SSR merge with height fog & scattering)
//
// Round 3 upgrades:
//  1. Exact point-loaded depth (sDepth.Load) eliminates fake bilinear silhouette depth curtains that caused 4-6 ghost silhouettes of characters across grazing glass panes.
//  2. True physical front-crossing check (prevRayLinZ <= sceneLinZ + frontMargin) guarantees rays passing BEHIND a foreground object can never false-hit its silhouette.
//  3. Rough-floor thin-sliver stability guard (rejects isolated 1-texel wire/bar depth spikes on semi-gloss floors under DLAA jitter, fixing umbrella-stand flicker).
//  4. Near-plane-clipped 3D view-space ray projection + normal bias + backface rejection + roughness-matched mip diffusion.

#ifndef SSR_PASS
#define SSR_PASS 0
#endif

float3 DecodeOctahedralNormal(float2 enc)
{
	float2 f = enc * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	if (n.z < 0.0)
	{
		n.xy = (1.0 - abs(n.yx)) * (n.xy >= 0.0 ? 1.0 : -1.0);
	}
	return normalize(n);
}

#if SSR_PASS == 0

cbuffer Globals : register(b0)
{
	row_major float4x4 mP2V : packoffset(c0);
	row_major float4x4 mV2P : packoffset(c4);
	int nMaxRaySmpl : packoffset(c8.x);
	float4 vReflParam : packoffset(c9);
	float4 vDepthParam : packoffset(c10);
	float4 vDepthFadeParam : packoffset(c11);
	float4 vSampleEdgeFadeParam : packoffset(c12);
}

cbuffer LumaSSRSettings : register(b1)
{
	float2 ssrJitter; // Full-resolution DLAA viewport jitter in pixels (0 when DLAA is off)
	float2 ssrPad;
}

SamplerState __smpsDepth : register(s0);
SamplerState __smpsScene : register(s1);
SamplerState __smpsSceneNormal : register(s2);

Texture2D<float4> sDepth : register(t0);
Texture2D<float4> sScene : register(t1);
Texture2D<float4> sSceneNormal : register(t2);

float LinearizeDepth(float z)
{
	return 1.0 / max(saturate(z) * vDepthParam.x + vDepthParam.y, 1e-6);
}

float LoadDepthPoint(float2 uv, int2 depthSize)
{
	const int2 p = clamp(int2(uv * float2(depthSize)), int2(0, 0), depthSize - 1);
	return sDepth.Load(int3(p, 0)).x;
}

float InterleavedGradientNoise(float2 pos)
{
	return frac(52.9829189 * frac(dot(pos, float2(0.06711056, 0.00583715))));
}

float4 main(
	float4 pos : SV_Position0,
	float4 clip : TEXCOORD0,
	float2 uv : TEXCOORD1) : SV_Target0
{
	uint depthW, depthH;
	sDepth.GetDimensions(depthW, depthH);
	const int2 depthSize = max(int2(depthW, depthH), int2(1, 1));

	const float depth = LoadDepthPoint(uv, depthSize);
	if (depth >= 0.99999)
		return 0.0;

	uint fullW, fullH;
	sSceneNormal.GetDimensions(fullW, fullH);
	const float2 fullSize = max(float2(fullW, fullH), 1.0);
	const float2 invFull = 1.0 / fullSize;

	const float4 gb2 = sSceneNormal.SampleLevel(__smpsSceneNormal, uv, 0);
	const float gloss = gb2.w;
	// Skip ultra-matte surfaces (linoleum floors are ~0.051, so keep >= 0.025)
	if (gloss < 0.025)
		return 0.0;

	const float2 jitterUV = ssrJitter * invFull;
	const float2 unjitterClip = clip.xy + float2(-ssrJitter.x, ssrJitter.y) * (2.0 * invFull);

	// Reconstruct true unjittered view-space position (row vector * mP2V, RH view space looking along -Z)
	const float4 viewH = mul(float4(unjitterClip, depth, 1.0), mP2V);
	const float3 viewPos = viewH.xyz / viewH.w;
	const float startLinZ = LinearizeDepth(depth);

	// Decode octahedral view-space normal
	const float3 viewNormal = DecodeOctahedralNormal(gb2.xy);

	// Reflection vector in view space
	const float3 viewIncident = normalize(viewPos);
	const float3 reflUnit = normalize(reflect(viewIncident, viewNormal));

	// Reject rays grazing almost parallel to bumpy ground or pointing toward camera.
	const float roughFactor = saturate(1.0 - gloss * 2.5);
	const float rayLift = smoothstep(lerp(0.02, 0.09, roughFactor), lerp(0.10, 0.28, roughFactor), dot(reflUnit, viewNormal));
	const float angleFade = (1.0 - smoothstep(-0.12, 0.42, reflUnit.z)) * rayLift;
	if (angleFade <= 0.001)
		return 0.0;

	// Push origin slightly off surface along normal to eliminate self-intersection on curved/bumpy surfaces
	const float normalBias = clamp(startLinZ * lerp(0.0035, 0.0085, roughFactor), lerp(0.45, 1.5, roughFactor), 9.0);
	const float3 viewStart = viewPos + viewNormal * normalBias;

	// Clip 3D ray cleanly against near plane before projecting to NDC
	const float nearZ = 1.0 / max(vDepthParam.y, 1e-4);
	float maxDist = clamp(startLinZ * 2.2, 140.0, 2800.0);
	if (reflUnit.z > 1e-4)
	{
		const float toNear = (-nearZ - 2.0 - viewStart.z) / reflUnit.z;
		if (toNear <= 1.0)
			return 0.0;
		maxDist = min(maxDist, toNear);
	}
	const float3 viewEnd = viewStart + reflUnit * maxDist;

	const float4 startClipH = mul(float4(viewStart, 1.0), mV2P);
	const float4 endClipH   = mul(float4(viewEnd, 1.0), mV2P);
	if (startClipH.w <= 1e-4 || endClipH.w <= 1e-4)
		return 0.0;

	const float3 startNDC = startClipH.xyz / startClipH.w;
	const float3 endNDC   = endClipH.xyz / endClipH.w;

	// Project endpoints into jittered sDepth UV space
	const float3 startRay = float3(startNDC.xy * float2(0.5, -0.5) + 0.5 + jitterUV, startNDC.z);
	const float3 endRay   = float3(endNDC.xy * float2(0.5, -0.5) + 0.5 + jitterUV, endNDC.z);
	const float3 seg = endRay - startRay;

	const float uvLen = length(seg.xy);
	const float halfTexel = 1.0 / max(float(min(depthSize.x, depthSize.y)), 1.0);
	if (uvLen < halfTexel * 2.5)
		return 0.0;

	// Clip segment strictly within screen bounds and max UV travel (never extrapolate beyond t=1)
	float scale = min(1.0, 0.48 / uvLen);
	if (seg.x > 1e-6)  scale = min(scale, (0.998 - startRay.x) / seg.x);
	if (seg.x < -1e-6) scale = min(scale, (0.002 - startRay.x) / seg.x);
	if (seg.y > 1e-6)  scale = min(scale, (0.998 - startRay.y) / seg.y);
	if (seg.y < -1e-6) scale = min(scale, (0.002 - startRay.y) / seg.y);
	if (scale <= 0.0)
		return 0.0;

	const float3 fullRay = seg * scale;
	const float travelUv = length(fullRay.xy);
	// Skip at least 2.5..5.0 half-res texels away from origin to kill self-hits
	const float skipTexels = lerp(2.5, 5.0, roughFactor);
	const float tMin = min(0.35, (halfTexel * skipTexels) / max(travelUv, 1e-5));
	if (tMin >= 0.95)
		return 0.0;

	// Fine 80-step march with gentle roughness-scaled IGN jitter (0 on mirror glass -> zero comb dither)
	const float noise = InterleavedGradientNoise(floor(pos.xy));
	const float jitterAmp = lerp(0.0, 0.35, saturate(1.0 - gloss * 1.4));

	static const int kSteps = 80;
	float prevT = tMin;
	const float3 initPos = startRay + fullRay * tMin;
	float prevRayLinZ = LinearizeDepth(initPos.z);
	float hitHi = -1.0;
	float hitDiff = 0.0;
	float hitThickness = 4.0;
	float hitSceneLinZ = 0.0;
	int behindOccluderSteps = 0;
	int stepsSinceBehind = 999;

	[loop]
	for (int i = 1; i <= kSteps; i++)
	{
		const float u = (float(i) - 0.5 + (noise - 0.5) * jitterAmp) / float(kSteps);
		const float t = lerp(tMin, 1.0, lerp(u, u * u, 0.45));
		const float3 samplePos = startRay + fullRay * t;

		if (any(samplePos.xy <= 0.001) || any(samplePos.xy >= 0.999) || samplePos.z >= 0.99999 || samplePos.z <= 0.0)
			break;

		const float rayLinZ = LinearizeDepth(samplePos.z);
		const float sceneZ = LoadDepthPoint(samplePos.xy, depthSize);
		if (sceneZ < 0.99999 && samplePos.z >= sceneZ)
		{
			const float sceneLinZ = LinearizeDepth(sceneZ);
			const float diff = rayLinZ - sceneLinZ;
			const float stepDz = abs(rayLinZ - prevRayLinZ);
			// True physical front-crossing test: at the previous step, the ray MUST have been in front of (or near) THIS surface's depth!
			// Rays traveling behind a foreground character (prevRayLinZ >> sceneLinZ) fail immediately — completely eliminating ghost silhouettes!
			const float frontMargin = clamp(max(stepDz * 1.35, sceneLinZ * 0.015), 2.5, 32.0);
			const float coarseThickness = clamp(max(stepDz * 2.0, sceneLinZ * 0.025), 3.0, 56.0);
			if (diff >= 0.0 && diff < coarseThickness && prevRayLinZ <= sceneLinZ + frontMargin)
			{
				// 6-step point-sampled binary search (no bilinear silhouette curtains!)
				float lo = prevT;
				float hi = t;
				float bestDiff = diff;
				float bestSceneLinZ = sceneLinZ;
				[unroll]
				for (int b = 0; b < 6; b++)
				{
					const float mid = 0.5 * (lo + hi);
					const float3 midPos = startRay + fullRay * mid;
					const float midSceneZ = LoadDepthPoint(midPos.xy, depthSize);
					if (midSceneZ < 0.99999 && midPos.z >= midSceneZ)
					{
						const float mSceneLinZ = LinearizeDepth(midSceneZ);
						const float mDiff = LinearizeDepth(midPos.z) - mSceneLinZ;
						// Ensure binary step stays on the same continuous surface (not snapping to a foreground silhouette)
						if (mDiff >= 0.0 && mDiff < coarseThickness && abs(mSceneLinZ - bestSceneLinZ) < max(bestSceneLinZ * 0.08, 25.0))
						{
							hi = mid;
							bestDiff = mDiff;
							bestSceneLinZ = mSceneLinZ;
							continue;
						}
					}
					lo = mid;
				}
				const float fineStepDz = stepDz * (1.0 / 24.0);
				const float fineThickness = clamp(max(fineStepDz * 3.0, bestSceneLinZ * 0.014), 1.8, 32.0);
				if (bestDiff >= 0.0 && bestDiff < fineThickness)
				{
					hitHi = hi;
					hitDiff = bestDiff;
					hitThickness = fineThickness;
					hitSceneLinZ = bestSceneLinZ;
					break;
				}
			}
			else if (diff > max(coarseThickness, sceneLinZ * 0.06))
			{
				// Ray passed deeply behind a foreground occluder (e.g. character standing in front of a pillar/wall)
				behindOccluderSteps++;
				stepsSinceBehind = 0;
			}
			else
			{
				stepsSinceBehind++;
			}
		}
		else
		{
			stepsSinceBehind++;
		}
		prevT = t;
		prevRayLinZ = rayLinZ;
	}

	if (hitHi < 0.0)
		return 0.0;

	const float hi = hitHi;
	const float3 bestPos = startRay + fullRay * hitHi;

	// Guard against hitting the back side of a foreground silhouette
	const float3 hitNormal = DecodeOctahedralNormal(sSceneNormal.SampleLevel(__smpsSceneNormal, bestPos.xy, 0).xy);
	const float backfaceFade = 1.0 - smoothstep(0.05, 0.45, dot(reflUnit, hitNormal));
	if (backfaceFade <= 0.001)
		return 0.0;

	// Disocclusion & thin-sliver guard (works on BOTH mirror glass and rough floors):
	// 1. If a ray passed behind a foreground occluder and hits a background sliver peeking out next to that
	//    occluder (or any hit pixel sits within 1..3 half-res texels of a much closer foreground silhouette cliff),
	//    fading it out eliminates repeated ghost silhouette crescents in glass & prevents foreground hair bleed.
	// 2. On rough/semi-gloss floors (gloss < 0.45), also dampens isolated 1-texel depth slivers (wire rack bars).
	const int2 hp = clamp(int2(bestPos.xy * float2(depthSize)), int2(3, 3), depthSize - 4);
	const float zL1 = LinearizeDepth(sDepth.Load(int3(hp + int2(-1, 0), 0)).x);
	const float zR1 = LinearizeDepth(sDepth.Load(int3(hp + int2( 1, 0), 0)).x);
	const float zU1 = LinearizeDepth(sDepth.Load(int3(hp + int2( 0,-1), 0)).x);
	const float zD1 = LinearizeDepth(sDepth.Load(int3(hp + int2( 0, 1), 0)).x);
	const float zL3 = LinearizeDepth(sDepth.Load(int3(hp + int2(-3, 0), 0)).x);
	const float zR3 = LinearizeDepth(sDepth.Load(int3(hp + int2( 3, 0), 0)).x);
	const float zU2 = LinearizeDepth(sDepth.Load(int3(hp + int2( 0,-2), 0)).x);
	const float zD2 = LinearizeDepth(sDepth.Load(int3(hp + int2( 0, 2), 0)).x);

	const float minNear1 = min(min(zL1, zR1), min(zU1, zD1));
	const float minNear3 = min(min(zL3, zR3), min(zU2, zD2));
	const float fgCliff = max(hitSceneLinZ * 0.045, 22.0);
	// Reject background slivers tucked right beside a foreground silhouette (Hinako's reflection itself is the foreground, so minNear >= hitSceneLinZ!)
	float disoccFade = 1.0 - smoothstep(fgCliff * 0.55, fgCliff, hitSceneLinZ - minNear1);
	disoccFade *= 1.0 - 0.85 * smoothstep(fgCliff * 0.85, fgCliff * 1.4, hitSceneLinZ - minNear3);
	// If the ray JUST emerged from behind a foreground occluder (within 3 steps), reject the immediate disocclusion border
	// while still allowing wide open unobstructed surfaces (e.g. hallway floor far past a character's legs) to reflect cleanly!
	if (behindOccluderSteps >= 2 && stepsSinceBehind <= 3)
		disoccFade *= smoothstep(1.0, 4.0, float(stepsSinceBehind));

	float sliverStability = disoccFade;
	if (gloss < 0.45)
	{
		const float zTol = max(hitSceneLinZ * 0.05, 16.0);
		float agree = 0.0;
		agree += abs(zL1 - hitSceneLinZ) < zTol ? 0.25 : 0.0;
		agree += abs(zR1 - hitSceneLinZ) < zTol ? 0.25 : 0.0;
		agree += abs(zU1 - hitSceneLinZ) < zTol ? 0.25 : 0.0;
		agree += abs(zD1 - hitSceneLinZ) < zTol ? 0.25 : 0.0;
		sliverStability *= lerp(smoothstep(0.20, 0.70, agree), 1.0, smoothstep(0.25, 0.45, gloss));
	}
	if (sliverStability <= 0.001)
		return 0.0;

	// Sample straight scene color (clamped safe against negative/NaN, softly limited near 1.0 to match original 8-bit sScene range)
	float3 hitColor = sScene.SampleLevel(__smpsScene, bestPos.xy, 0).rgb;
	if (!all(hitColor >= 0.0 && hitColor <= 65000.0))
		hitColor = 0.0;
	// By the brightest channel, so that colored lights keep their hue.
	// SDR keeps vanilla's 1.35 ceiling; HDR lifts the soft rolloff ceiling (passed via ssrPad.y) so sunlit windows and Heartscape crystals glint in reflections.
	const float peak = max(hitColor.r, max(hitColor.g, hitColor.b));
	const float over = max(peak - 1.0, 0.0);
	const float overCeiling = ssrPad.y > 0.0 ? ssrPad.y : 0.35;
	hitColor *= (min(peak, 1.0) + (over / (1.0 + over)) * overCeiling) / max(peak, 1e-6);

	// Smooth screen-border, travel-distance, depth-thickness, camera-angle, backface, and sliver fades
	const float2 borderDist = min(bestPos.xy, 1.0 - bestPos.xy);
	const float edgeFade = smoothstep(0.0, 0.10, min(borderDist.x, borderDist.y));
	const float distFade = 1.0 - smoothstep(0.55, 1.0, hi);
	const float depthFade = 1.0 - smoothstep(hitThickness * 0.40, hitThickness, hitDiff);

	const float confidence = saturate(edgeFade * distFade * depthFade * angleFade * backfaceFade * sliverStability);
	return float4(hitColor, confidence);
}

#elif SSR_PASS == 1

// 13-tap dual-ring confidence-weighted normalized mip downsample (replaces 0x82B7A1AA).
// Prevents missed black pixels (alpha == 0) from diluting valid hit RGB toward pitch-black while producing creamy diffused higher mips.
SamplerState __smpsMipSource : register(s0);
Texture2D<float4> sMipSource : register(t0);

float4 main(
	float4 pos : SV_Position0,
	float2 uv : TEXCOORD0) : SV_Target0
{
	uint w, h;
	sMipSource.GetDimensions(w, h);
	const float2 texel = 1.0 / max(float2(w, h), 1.0);

	static const float2 offsets[13] = {
		float2( 0.0,  0.0),
		float2(-1.0,  0.0), float2( 1.0,  0.0), float2( 0.0, -1.0), float2( 0.0,  1.0),
		float2(-1.0, -1.0), float2( 1.0, -1.0), float2(-1.0,  1.0), float2( 1.0,  1.0),
		float2(-2.0,  0.0), float2( 2.0,  0.0), float2( 0.0, -2.0), float2( 0.0,  2.0)
	};
	static const float weights[13] = {
		0.20,
		0.11, 0.11, 0.11, 0.11,
		0.055, 0.055, 0.055, 0.055,
		0.035, 0.035, 0.035, 0.035
	};

	float3 colorSum = 0.0;
	float colorWeight = 0.0;
	float alphaSum = 0.0;

	[unroll]
	for (int i = 0; i < 13; i++)
	{
		float4 s = sMipSource.SampleLevel(__smpsMipSource, uv + offsets[i] * texel, 0);
		if (!all(s >= 0.0 && s <= 65000.0))
			s = 0.0;
		const float a = saturate(s.a);
		const float w = weights[i];
		const float cw = w * a;
		colorSum += max(s.rgb, 0.0) * cw;
		colorWeight += cw;
		alphaSum += a * w;
	}

	const float3 straightColor = colorWeight > 1e-5 ? (colorSum / colorWeight) : 0.0;
	return float4(straightColor, saturate(alphaSum));
}

#else

// Faithful mrlr replacement (replaces 0x04C34C60) with exact height fog, atmospheric scattering, Fresnel,
// specular occlusion, DLAA unjittered world position, NaN/speck guard, and true roughness-matched gloss diffusion.
cbuffer Globals : register(b0)
{
	float4 litDir : packoffset(c0);
	float4 litCol : packoffset(c1);
	float4 vEye : packoffset(c2);
	int hFogType[3] : packoffset(c3);
	float4 cHFog[3] : packoffset(c6);
	float4 hFogParam[3] : packoffset(c9);
	float hFogFlucPrms[60] : packoffset(c12);
	int nClstPtch[2] : packoffset(c72);
	float4 vClstZPrm : packoffset(c74);
	float4 vPartialP2V : packoffset(c75);
	float4 fog : packoffset(c76);
	float4 Scat[4] : packoffset(c77);
	row_major float4x4 mV2W : packoffset(c81);
	row_major float4x4 mP2W : packoffset(c85);
	float4 vAmbParam : packoffset(c89);
	float4 vAmbSpcScl : packoffset(c90);
	float4 vAmbOccRat : packoffset(c91);
	float4 vAmbSpcWgt : packoffset(c92);
	float4 vMerge : packoffset(c93);
}

cbuffer LumaSSRSettings : register(b1)
{
	float2 ssrJitter; // Full-resolution DLAA viewport jitter in pixels (0 when DLAA is off)
	float2 ssrPad;
}

SamplerState __smpsRLR : register(s4);
SamplerState __smpsAmbSpc0 : register(s9);

Texture2D<float4> sDepth : register(t0);
Texture2D<float4> sGBuf0 : register(t1);
Texture2DArray<float4> sGBuf1 : register(t2);
Texture2D<float4> sGBuf2 : register(t3);
Texture2D<float4> sRLR : register(t4);
Texture2D<float4> sScene : register(t5);
TextureCube<float4> sAmbSpc0 : register(t9);

float LinoleumHash21(float2 p)
{
	p = frac(p * float2(0.1031, 0.1030));
	p += dot(p, p.yx + 33.33);
	return frac((p.x + p.y) * p.x);
}

// World-locked smooth value noise for crisp 4K speckled waxed school linoleum reflections (never swims with camera!)
float LinoleumNoise2D(float2 p)
{
	const float2 i = floor(p);
	const float2 f = frac(p);
	const float2 u = f * f * (3.0 - 2.0 * f);
	const float a = LinoleumHash21(i);
	const float b = LinoleumHash21(i + float2(1.0, 0.0));
	const float c = LinoleumHash21(i + float2(0.0, 1.0));
	const float d = LinoleumHash21(i + float2(1.0, 1.0));
	return lerp(lerp(a, b, u.x), lerp(c, d, u.x), u.y);
}

float3 ApplyHeightFogLayer(float3 color, float3 worldPos, float viewDist, int fogType, float4 fogColor, float4 fogParam, int flucBase)
{
	const float alpha = saturate(fogColor.w);
	const bool used = all(isfinite(fogParam)); // The game leaves inf/nan in slots that it doesn't use
	const float distFactor = used ? saturate(viewDist * fogParam.z + fogParam.w) : 0.0;
	float3 result = color;
	[branch]
	if (alpha > 0.0001 && distFactor > 0.0001 && fogType >= 0 && fogType <= 2)
	{
		float wave = 0.0;
		[unroll]
		for (int i = 0; i < 20; i += 5)
		{
			const float ax = (worldPos.x * hFogFlucPrms[flucBase + i + 1] + hFogFlucPrms[flucBase + i + 2]) * 6.283185;
			const float az = (worldPos.z * hFogFlucPrms[flucBase + i + 3] + hFogFlucPrms[flucBase + i + 4]) * 6.283185;
			wave += (cos(ax) + cos(az)) * hFogFlucPrms[flucBase + i];
		}
		float h = saturate((wave + worldPos.y) * fogParam.x + fogParam.y);
		if (fogType == 1)
			h = 1.0 - exp2(h * -1.442695);
		else if (fogType == 2)
			h = 1.0 - exp2(h * h * -1.442695);
		const float factor = h * alpha * distFactor;
		result = lerp(color, fogColor.xyz, factor);
	}
	return result;
}

float4 main(
	float4 pos : SV_Position0,
	float4 clip : TEXCOORD0) : SV_Target0
{
	const int3 pix = int3(int2(pos.xy), 0);
	const float depth = sDepth.Load(pix).x;
	if (depth == 1.0)
		discard;

	uint w, h;
	sDepth.GetDimensions(w, h);
	const float2 size = max(float2(w, h), 1.0);
	const float2 unjitterClip = clip.xy + float2(-ssrJitter.x, ssrJitter.y) * (2.0 / size);

	const float4 gb2 = sGBuf2.Load(pix);
	const float gloss = gb2.w;
	const float3 viewNormal = DecodeOctahedralNormal(gb2.xy);
	const float3 worldNormal = mul(viewNormal, (float3x3)mV2W);

	const float4 worldH = mul(float4(unjitterClip, depth, 1.0), mP2W);
	const float3 worldPos = worldH.xyz / worldH.w;

	const float viewDist = dot(mV2W[2].xyz, mV2W[3].xyz - worldPos);
	const float fogDist = viewDist * fog.x + fog.y;

	const float3 f0 = sGBuf1.Load(int4(pix.xy, 0, 0)).xyz;
	const float4 gb0 = sGBuf0.Load(pix);
	const float occ = gb0.w;
	const float albLum = dot(max(gb0.rgb, 0.0), float3(0.2126, 0.7152, 0.0722));

	const float3 viewDir = normalize(vEye.xyz - worldPos);
	const float ndotv = saturate(dot(worldNormal, viewDir));
	const float specOcc = saturate((occ + ndotv) * (occ + ndotv) + occ - 1.0);

	// sRLR was rendered in the same jittered pixel space as sGBuf/sDepth, so sample at screen UV
	const float2 uv = clip.xy * float2(0.5, -0.5) + 0.5;

	// Roughness-aware Fresnel (exact game formula) + opaque classroom frosted-glass detection
	// Dark screens (laptops & TVs with albLum < 0.12) are excluded from frosted glass and promoted to crisp dark reflective glass,
	// matching PackHalfResInputs in Luma_BR_DXR_PackInputs.hlsl while leaving frosted doors (albLum 0.22..0.44) & windows (0.17..0.49) untouched!
	const float f0Max = max(f0.r, max(f0.g, f0.b));
	const float f0Min = min(f0.r, min(f0.g, f0.b));
	const float vertPane = 1.0 - smoothstep(0.15, 0.30, abs(worldNormal.y));
	const float achromaticF0 = 1.0 - smoothstep(0.03, 0.07, f0Max - f0Min);
	const float darkF0Band = smoothstep(0.32, 0.36, f0Max) * (1.0 - smoothstep(0.55, 0.59, f0Max));
	const float belowFrostedF0 = 1.0 - smoothstep(0.478, 0.490, f0Max);
	const float darkScreenLum = max(1.0 - smoothstep(0.095, 0.125, albLum), belowFrostedF0 * (1.0 - smoothstep(0.22, 0.26, albLum)));
	const float darkScreenW = vertPane * achromaticF0 * darkF0Band
		* smoothstep(0.40, 0.45, gloss) * (1.0 - smoothstep(0.71, 0.76, gloss))
		* darkScreenLum;
	const float crtScreenW = vertPane * achromaticF0
		* smoothstep(0.43, 0.47, f0Max)
		* smoothstep(0.225, 0.250, gloss) * (1.0 - smoothstep(0.370, 0.395, gloss))
		* (1.0 - smoothstep(0.250, 0.300, albLum));
	const float screenW = saturate(max(darkScreenW, crtScreenW));
	const float frostedGlassW = vertPane
		* smoothstep(0.45, 0.65, gloss)
		* smoothstep(0.45, 0.48, f0Max) * (1.0 - smoothstep(0.52, 0.55, f0Max))
		* achromaticF0
		* smoothstep(0.095, 0.130, albLum)
		* (1.0 - screenW);
	// Exterior school building panes: smooth clear glass authored as gloss 101/255, f0 32/255 (keep in sync with DXR_ExteriorPaneWeight)
	const float exteriorPaneW = vertPane
		* smoothstep(0.368, 0.382, gloss) * (1.0 - smoothstep(0.405, 0.418, gloss))
		* smoothstep(0.105, 0.116, f0Max) * (1.0 - smoothstep(0.134, 0.146, f0Max))
		* achromaticF0;
	const float linoWeight = smoothstep(0.78, 0.90, worldNormal.y)
		* smoothstep(0.025, 0.042, gloss)
		* (1.0 - smoothstep(0.10, 0.15, gloss))
		* smoothstep(0.025, 0.050, f0Max);
	float linoSpeckle = 0.5;
	float linoNearFade = 0.0;
	if (linoWeight > 0.001)
	{
		const float camDist = length(worldPos - vEye.xyz);
		linoNearFade = 1.0 - smoothstep(450.0, 1400.0, camDist);
		const float2 wp = worldPos.xz;
		const float spFine = LinoleumNoise2D(wp * 0.65);                         // ~1.5 cm vinyl terrazzo flecks
		const float spMed  = LinoleumNoise2D(wp * 0.22 + float2(19.3, 11.7));    // ~4.5 cm wax polish variation
		const float spGrain = saturate(spFine * 0.68 + spMed * 0.32);
		linoSpeckle = lerp(0.45, spGrain, linoNearFade);
	}

	const float3 fMax = max(gloss.xxx, f0);
	const float om = 1.0 - ndotv;
	const float om2 = om * om;
	const float fresnelPow = om2 * om2 * om;
	float3 fresnel = lerp(f0, fMax, fresnelPow);
	if (linoWeight > 0.001)
	{
		// Glossy yet tactile speckled-rough floor reflection: micro-flecks catch crisp sheen while matte flecks break it up
		const float glossFleck = saturate(1.0 - linoSpeckle);
		const float speckleGain = lerp(0.95, 1.85, glossFleck * glossFleck);
		const float floorBoost = lerp(1.22, speckleGain, linoNearFade);
		const float3 linoFresnel = min(fresnel * floorBoost, float3(0.45, 0.45, 0.45));
		fresnel = lerp(fresnel, linoFresnel, linoWeight);
	}
	// Slightly stronger overall reflection on frosted classroom glass; crisp realistic dark glass Fresnel on TVs & laptops
	fresnel = min(fresnel * lerp(1.0, 1.12, frostedGlassW), max(fresnel, 1.0));
	if (screenW > 0.001)
	{
		const float3 screenFresnel = lerp(min(f0, float3(0.24, 0.24, 0.24)), max(f0, float3(0.85, 0.85, 0.85)), fresnelPow);
		fresnel = lerp(fresnel, screenFresnel, screenW);
	}

	const float occWeight = occ * vAmbOccRat.z + vAmbOccRat.w;
	const float fresnelMax = max(fresnel.r, max(fresnel.g, fresnel.b));
	const float specMetric = fresnelMax * max(occWeight, 0.0);
	[branch]
	if (linoWeight <= 0.001 && specMetric < 0.0015)
	{
		const float4 scene = sScene.Load(pix);
		return float4(max(scene.rgb, 0.0), scene.a);
	}

	// On opaque frosted classroom windows, sample the ambient cubemap at a softly diffused frosted mip
	// (preserving vanilla's luminous translucent milky feel) and blend with cleanly denoised, softly diffused DXR reflections.
	const float effGloss = lerp(lerp(gloss, min(gloss, 0.38), frostedGlassW), 0.96, screenW);
	const float mipLod = vAmbParam.z * (1.0 - effGloss);
	const float3 reflWorld = reflect(-viewDir, worldNormal);
	float3 cubemap = sAmbSpc0.SampleLevel(__smpsAmbSpc0, reflWorld, mipLod).rgb;
	cubemap = max(cubemap, 0.0) * vAmbSpcWgt.x * vAmbParam.y * vAmbSpcScl.rgb;

	// True roughness-matched diffusion: waxed linoleum uses speckle-modulated mid-mip diffusion,
	// opaque frosted classroom windows sample smooth satin frosted mip (~0.95) for creamy noise-free diffusion without wide smearing,
	// water keeps sharp mip (<= 0.25) so distant horizon buildings stay crisp, and other DXR surfaces cap at 1.0!
	const float isWater = smoothstep(0.82, 0.88, gloss) * smoothstep(0.55, 0.72, worldNormal.y);
	const float baseLod = (ssrPad.x > 0.5) ? min(mipLod, lerp(1.0, 0.25, isWater)) : clamp(mipLod, 0.0, 4.95);
	const float frostedLod = lerp(baseLod, 1.05, frostedGlassW);
	// Exterior panes trace an exact mirror ray: a slight softening hides the hard outlines of the foliage cards in the ray tracing scene
	const float paneLod = (ssrPad.x > 0.5) ? lerp(frostedLod, 1.4, exteriorPaneW) : frostedLod;
	const float rlrLod = lerp(lerp(paneLod, lerp(1.55, 2.75, linoSpeckle), linoWeight), 0.0, screenW);
	float4 rlr = sRLR.SampleLevel(__smpsRLR, uv, rlrLod);
	const float alphaLod = clamp(max(vMerge.y, rlrLod * 0.95), 0.0, 4.6);
	if (rlrLod > alphaLod)
		rlr.a = sRLR.SampleLevel(__smpsRLR, uv, alphaLod).a;
	if (!all(rlr >= 0.0 && rlr <= 65000.0))
		rlr = 0.0;
	rlr.rgb = max(rlr.rgb, 0.0);
	rlr.a = saturate(rlr.a);

	// Let 3D DXR hits dominate on clear glass & waxed floors; on opaque frosted classroom windows,
	// blend cleanly denoised frosted DXR (~66%) with luminous milky classroom cubemap (~34%) so reflections stay
	// softly diffused, boil-free, and localized without turning into a mirror or smearing wide!
	const float baseRoughAtten = lerp(lerp(0.75, 1.0, smoothstep(0.05, 0.25, gloss)), 0.88, linoWeight);
	const float roughAtten = lerp(lerp(baseRoughAtten, 0.66, frostedGlassW), 1.0, screenW);
	const float blend = saturate(rlr.a * vMerge.x * roughAtten);

	// Atmospheric scattering (exact game formula) computed before cubemap merge so off-screen water sky
	// reflections match the live horizon inscatter smoothly with zero seam at the top screen border.
	const float cosTheta = dot(viewDir, litDir.xyz);
	const float3 ext = saturate(exp2(fogDist * Scat[0].xyz));
	const float phaseDenom = max(Scat[2].w * cosTheta + Scat[3].w, 0.0001);
	const float invSqrtPhase = rsqrt(max(phaseDenom, 1e-6));
	const float miePhase = invSqrtPhase * invSqrtPhase * invSqrtPhase;
	const float rayleighPhase = cosTheta * cosTheta + 1.0;
	const float3 inscatter = Scat[2].xyz * rayleighPhase + Scat[3].xyz * miePhase + Scat[1].xyz;

	// True 360-degree game-authored sky cubemap on water: matches vanilla's sky exposure across School Pool,
	// Daytime Beach Resort, Dusk Tropical Common, and Sunken Ruins with zero milky whiteout or neon-cobalt blowup.
	const float3 waterCubemap = cubemap;
	float3 reflColor = lerp(lerp(cubemap, waterCubemap, isWater), rlr.rgb, blend);

	// 3-layer height fog & atmospheric scattering (exact game formula for non-water surfaces).
	// On water, mrlr is hardware additive-blended (ONE, ONE) on top of ds-cllrr which ALREADY added the full
	// (1 - ext) * inscatter atmospheric veil once. Adding height fog (cHFog blue up to 4.5!) and inscatter a second
	// time blows far water blue out to ~2.2+ and buries reflected distant ruins. Attenuating water reflections strictly
	// by atmospheric transmittance ext produces exact single-scattered radiative transfer:
	//   ext * [(1 - F) * waterBody + F * reflColor] + (1 - ext) * inscatter
	float3 foggedRefl = ApplyHeightFogLayer(reflColor, worldPos, viewDist, hFogType[0], cHFog[0], hFogParam[0], 0);
	foggedRefl = ApplyHeightFogLayer(foggedRefl, worldPos, viewDist, hFogType[1], cHFog[1], hFogParam[1], 20);
	foggedRefl = ApplyHeightFogLayer(foggedRefl, worldPos, viewDist, hFogType[2], cHFog[2], hFogParam[2], 40);
	const float3 stdRefl = lerp(inscatter, foggedRefl, ext);
	// On water, keep crisp atmospheric transmittance (slightly lifted for far legibility) with zero double-added fog/inscatter
	const float3 waterRefl = reflColor * lerp(ext, sqrt(ext), 0.35);
	reflColor = lerp(stdRefl, waterRefl, isWater);

	// Specular occlusion & physical Schlick 5th-power water Fresnel (matching ds-cllrr's waterF & vanilla mrlr)
	const float3 waterFresnel = saturate(lerp(max(f0, float3(0.020, 0.022, 0.025)), fMax, fresnelPow));
	const float3 effFresnel = lerp(fresnel, waterFresnel, isWater);
	const float specFade = lerp(smoothstep(0.0015, 0.0045, specMetric), 1.0, max(linoWeight, isWater));
	const float3 shadedRefl = lerp(reflColor * effFresnel * occWeight, reflColor * effFresnel, specOcc) * occWeight * specFade;
	const float4 scene = sScene.Load(pix);
	return float4(max(scene.rgb + max(shadedRefl, 0.0), 0.0), scene.a);
}

#endif
