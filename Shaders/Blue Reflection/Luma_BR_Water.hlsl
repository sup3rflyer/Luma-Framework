// Upgrades the game's deferred water pipeline while preserving Mel Kishida's luminous pastel blue/lavender art direction:
//   WATER_PASS == 0 -> 0x48DAFA39 (package "objectriver_gb": GBuffer water normal/gloss pass)
//   WATER_PASS == 1 -> 0x9270319C (package "ds-cllrr": deferred water lighting, refraction, absorption & scattering)

#ifndef WATER_PASS
#define WATER_PASS 0
#endif

float2 EncodeOctahedralNormal(float3 n)
{
	n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
	if (n.z < 0.0)
	{
		n.xy = (1.0 - abs(n.yx)) * (n.xy >= 0.0 ? 1.0 : -1.0);
	}
	return n.xy * 0.5 + 0.5;
}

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

#if WATER_PASS == 0

// Exact objectriver_gb (0x48DAFA39) signature & 5-MRT packing, enhanced with multi-scale animated detail ripples
cbuffer Globals : register(b0)
{
	float4 mWV[3] : packoffset(c0);
	float4 vAlbedoColor : packoffset(c3);
	float4 vReflectance : packoffset(c4);
	float4 vAmbParam : packoffset(c5);
	float4 mRrW2T[3] : packoffset(c6);
	float fRrRefractiveIndex : packoffset(c9.x);
	float fRrTransparency : packoffset(c9.y);
	float4 vRrParam : packoffset(c10);
	float2 vD2Z : packoffset(c11);
	float4 vRrCameraPos : packoffset(c12);
	float4 vRrCameraDir : packoffset(c13);
	float4 vSurfaceColorScale : packoffset(c14);
}

SamplerState __smpsRiverNormalMap : register(s0);
Texture2D<float4> sRiverNormalMap : register(t0);

struct WaterGBufferOut
{
	float4 o0 : SV_Target0;
	float4 o1 : SV_Target1;
	float4 o2 : SV_Target2;
	float4 o3 : SV_Target3;
	float4 o4 : SV_Target4;
};

WaterGBufferOut main(
	float4 pos : SV_Position0,
	float4 tc0 : TEXCOORD0,
	float4 tc1 : TEXCOORD1,
	float4 tc2 : TEXCOORD2,
	float3 worldNormIn : TEXCOORD3)
{
	const float2 uv = tc2.zw;
	static const float TWO_PI = 6.2831853;

	// Seamless-looping liquid waves:
	// All UV transforms use EXACT INTEGER matrices so when the game wraps scrolling UV by 1.0,
	// every octave and analytical swell wraps by an exact integer period -> zero animation cut!
	// Light mip bias keeps crisp shimmering ripples (closer to vanilla's 0.0 bias) without far-field grain.
	const float2 nBase = sRiverNormalMap.SampleBias(__smpsRiverNormalMap, uv, 0.35).xy * 2.0 - 1.0;

	// Orthogonal integer lattice rotation (scale = sqrt(5)): (2u - v, u + 2v) & (-u - 2v, 2u - v)
	const float2 uvSwell = float2(uv.x * 2.0 - uv.y, uv.x + uv.y * 2.0);
	const float2 uvFlow  = float2(-uv.x - uv.y * 2.0, uv.x * 2.0 - uv.y);
	const float2 nSwell  = sRiverNormalMap.SampleBias(__smpsRiverNormalMap, uvSwell, 0.85).xy * 2.0 - 1.0;
	const float2 nFlow   = sRiverNormalMap.SampleBias(__smpsRiverNormalMap, uvFlow,  1.25).xy * 2.0 - 1.0;

	// Subtle analytical periodic cross-swells (exact integer harmonics of 2*pi*uv -> 100% seamless loop)
	const float p1 = TWO_PI * (uv.x * 2.0 + uv.y * 1.0);
	const float p2 = TWO_PI * (uv.x * 1.0 - uv.y * 2.0);
	const float p3 = TWO_PI * (uv.x * 3.0 + uv.y * 2.0);
	const float2 analyticGrad =
		float2(2.0,  1.0) * cos(p1) * 0.032 +
		float2(1.0, -2.0) * cos(p2) * 0.025 +
		float2(3.0,  2.0) * cos(p3) * 0.014;

	// Distance-aware fade on finer details so distant river stays calm and shimmer-free
	const float uvRate = length(fwidth(uv));
	const float detailFade = 1.0 - smoothstep(0.012, 0.075, uvRate);

	// Crisp, fluid wave slope so ripples read cleanly while DXR reflections of pools, resorts, ruins & sky stay smooth
	const float2 combinedXZ = (nBase * 0.62 + nSwell * (0.24 * detailFade) + nFlow * (0.14 * detailFade) + analyticGrad * (0.50 + 0.50 * detailFade)) * 0.56;
	const float3 worldNormal = normalize(float3(worldNormIn.x + combinedXZ.x, worldNormIn.y, worldNormIn.z + combinedXZ.y));

	// Transform to view space matching exact game mWV[3] dot products (note component order: x=mWV[0], y=mWV[1], z=mWV[2])
	const float3 viewNormal = normalize(float3(
		dot(mWV[0].xyz, worldNormal),
		dot(mWV[1].xyz, worldNormal),
		dot(mWV[2].xyz, worldNormal)));

	// Vanilla Common water authors vReflectance.w ~ 0.484 (soft satin sheen). Weight 0.86 lifts it to ~0.902 (230/255),
	// crossing DXR RTReflections' isWater threshold (>= 0.85) AND Denoise's crisp-mirror threshold (reflRough < 0.08).
	// Physical dielectric water F0 (0.020) keeps steep downward views of pool tiles & tropical reefs crystal clear while grazing angles reflect strongly.
	const float refinedGloss = saturate(lerp(vReflectance.w, 0.97, 0.86));
	const uint glossByte = uint(refinedGloss * 255.0);
	const float packedGloss = float(glossByte << 8) * (1.0 / 65536.0);
	const float3 waterF0 = max(vReflectance.rgb, float3(0.020, 0.022, 0.025));

	WaterGBufferOut o;
	o.o0 = float4(vAlbedoColor.rgb, 1.0);
	o.o1 = float4(waterF0, 0.125490); // Material ID 32/255
	o.o2 = float4(EncodeOctahedralNormal(viewNormal), 0.0, packedGloss);
	o.o3 = float4(fRrRefractiveIndex, fRrTransparency, 1.0, 0.0);
	o.o4 = float4(1.0, 1.0, 1.0, 1.0);
	return o;
}

#else

// Faithful ds-cllrr (0x9270319C) replacement preserving exact clustered lights, shadow mask, refraction,
// Beer-Lambert absorption & scattering, enhanced with delicate Kishida shallow-edge shimmer & crisp Fresnel glints.
cbuffer Globals : register(b0)
{
	float4 litDir[2] : packoffset(c0);
	float4 litCol[2] : packoffset(c2);
	float4 vEye : packoffset(c4);
	float4 vClstZPrm : packoffset(c5);
	int nClstPtch[2] : packoffset(c6);
	float2 vFadeDist : packoffset(c7.y);
	float3 vCameraPos : packoffset(c8);
	float3 vCameraDir : packoffset(c9);
	float2 vD2Z : packoffset(c10);
	float4 mRrW2T[3] : packoffset(c11);
	float4 fog : packoffset(c14);
	float4 Scat[4] : packoffset(c15);
	row_major float4x4 mV2W : packoffset(c19);
	row_major float4x4 mP2W : packoffset(c23);
	float4 vAmbOccRat : packoffset(c27);
}

cbuffer LumaWaterSettings : register(b1)
{
	float2 waterJitter; // Full-resolution DLAA viewport jitter in pixels (0 when DLAA is off)
	float2 waterPad;
}

SamplerState __smpsRefractionMap : register(s4);
SamplerState __smpsDepthMap : register(s5);

Texture2D<float4> sRefractionMap : register(t4);
Texture2D<float4> sDepthMap : register(t5);
Texture2D<float4> sDepth : register(t6);
Texture2D<float4> sGBuf0 : register(t7);
Texture2D<float4> sGBuf1 : register(t8);
Texture2D<float4> sGBuf2 : register(t9);
Texture2D<float4> sGBuf3 : register(t10);
Texture2D<float4> sGBuf5 : register(t11);

Buffer<uint> tCllLightIndices : register(t16);
Buffer<float4> tCllLightPositions : register(t17);
Buffer<float3> tCllLightAttributes : register(t18);
Buffer<uint> tCllLightExAttributes : register(t19);
Buffer<float3> tCllSptLightAttributes : register(t20);
Buffer<uint> tCllSptLightExAttributes : register(t21);

void EvaluateBlinnPhong(
	float3 lightDir, float3 lightColor, float3 N, float3 V,
	float3 f0, float3 invF0, float specPower, float specNorm, float specOcc, float occ,
	inout float3 diffAccum, inout float3 specAccum)
{
	const float ndotl = saturate(dot(N, lightDir));
	const float3 rad = lightColor * ndotl;
	const float3 H = normalize(V + lightDir);
	const float vdotH = saturate(dot(V, H));
	const float fresnel = pow(1.0 - vdotH, 5.0);
	const float3 F = f0 + invF0 * fresnel;
	const float ndoth = saturate(dot(N, H));
	const float spec = pow(max(ndoth, 1e-6), specPower) * specNorm;
	specAccum += rad * (F * spec) * specOcc;
	diffAccum += rad * occ;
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
	const float2 unjitterClip = clip.xy + float2(-waterJitter.x, waterJitter.y) * (2.0 / size);

	const float4 gb2 = sGBuf2.Load(pix);
	const float4 gb5 = sGBuf5.Load(pix); // rgb = ambient/GI, a = shadow mask
	const float3 viewNormal = DecodeOctahedralNormal(gb2.xy);
	float3 N = normalize(mul(viewNormal, (float3x3)mV2W));
	const float gloss = gb2.w;

	const float4 worldH = mul(float4(unjitterClip, depth, 1.0), mP2W);
	const float3 worldPos = worldH.xyz / worldH.w;

	const float viewDist = dot(mV2W[2].xyz, mV2W[3].xyz - worldPos);
	const float fogDist = viewDist * fog.x + fog.y;

	const float3 f0 = sGBuf1.Load(pix).xyz;
	const float4 gb0 = sGBuf0.Load(pix); // rgb = albedo, a = AO
	const float2 gb3 = sGBuf3.Load(pix).xy; // x = ior, y = transparency

	const float3 toEye = vEye.xyz - worldPos;
	const float3 V = normalize(toEye);
	const float specPower = exp2(gloss * 10.0 + 1.0);
	const float specNorm = specPower * 0.125 + 0.25;
	const float3 invF0 = 1.0 - f0;
	const float3 diffuseAlbedo = gb0.rgb * invF0;

	// Screen UV and underwater depth at current pixel (computed BEFORE shading so surface-tension meniscus tilts N cleanly!)
	// Clamp 1.5 texels inside screen bounds so D3D11 viewport-jittered border columns/rows (x=W-1 when jitter_x<0, y=H-1 when jitter_y<0,
	// where hardware viewport clipping leaves depth=1.0) never leak infinite sky depth into shoreline or ocean refraction!
	const float2 uvMargin = 1.5 / size;
	const float2 screenUV = (clip.xy / clip.w) * float2(0.5, -0.5) + 0.5;
	const float2 safeScreenUV = clamp(screenUV, uvMargin, 1.0 - uvMargin);
	const float3 toCam = vCameraPos - worldPos;
	const float bgRawDepth = sDepthMap.SampleLevel(__smpsDepthMap, safeScreenUV, 0).x;
	const float bgLinZ = 1.0 / max(saturate(vD2Z.y * bgRawDepth + vD2Z.x), 1e-6);
	const float waterLinZ = dot(-toCam, vCameraDir);
	const float waterDepth = max(bgLinZ - waterLinZ, 0.0);

	// Surface-tension meniscus where water wets banks, grass, and emerging stones:
	// Screen-space depth gradient points into deeper water; tilting N slightly toward the bank curves edge refraction & adds a wet meniscus glint.
	const float meniscusBand = exp(-waterDepth * 0.24) * smoothstep(0.0, 0.65, waterDepth);
	const float2 depthGradScreen = float2(ddx(waterDepth), ddy(waterDepth));
	const float gradLen = length(depthGradScreen);
	const float2 shoreDirScreen = gradLen > 1e-3 ? (-depthGradScreen / gradLen) : float2(0.0, 0.0);
	// Convert screen-space bank direction to world-space horizontal vector
	const float3 camRight = mV2W[0].xyz;
	const float3 camUp = mV2W[1].xyz;
	const float3 bankDirWorld = normalize(camRight * shoreDirScreen.x - camUp * shoreDirScreen.y + float3(0.0, 0.0001, 0.0));
	const float meniscusAmt = meniscusBand * saturate(gradLen * 0.65) * 0.30;
	N = normalize(N + float3(bankDirWorld.x, 0.0, bankDirWorld.z) * meniscusAmt);

	const float ndotv = saturate(dot(N, V));
	const float specOcc = saturate((gb0.w + ndotv) * (gb0.w + ndotv) + gb0.w - 1.0);

	// Directional lights 0 (shadowed) and 1
	float3 diffAccum = 0.0;
	float3 specAccum = 0.0;
	{
		float3 d0 = 0.0, s0 = 0.0;
		EvaluateBlinnPhong(-litDir[0].xyz, litCol[0].xyz, N, V, f0, invF0, specPower, specNorm, specOcc, gb0.w, d0, s0);
		diffAccum += d0 * gb5.w;
		specAccum += s0 * gb5.w;

		// Delicate Fresnel-weighted secondary sun halo around crisp glints (never creates a flat matte plastic blob)
		const float3 H0 = normalize(V - litDir[0].xyz);
		const float vdotH0 = saturate(dot(V, H0));
		const float3 F0_halo = f0 + invF0 * pow(1.0 - vdotH0, 5.0);
		const float broadSpec = pow(saturate(dot(N, H0)), 110.0) * 0.14 * gb5.w * specOcc;
		specAccum += litCol[0].xyz * F0_halo * broadSpec * lerp(float3(0.85, 0.92, 1.0), 1.0.xxx, 0.5);

		EvaluateBlinnPhong(-litDir[1].xyz, litCol[1].xyz, N, V, f0, invF0, specPower, specNorm, specOcc, gb0.w, diffAccum, specAccum);
	}

	// Clustered point & spot lights (exact game indexing)
	const float clstLinZ = depth * vClstZPrm.x + vClstZPrm.y;
	const uint slice = uint(max(log2(max(clstLinZ, 1e-6)) * vClstZPrm.z + vClstZPrm.w, 0.0));
	if (slice < 16u)
	{
		const uint2 tile = uint2(pos.xy * 0.015625); // / 64
		const uint clusterIdx = slice * uint(nClstPtch[1]) + tile.y * uint(nClstPtch[0]) + tile.x;
		const float fadeT = saturate(((-1.0 / clstLinZ) - vFadeDist.y) / max(vFadeDist.x - vFadeDist.y, 1e-6));
		const float fade = fadeT * fadeT * (3.0 - 2.0 * fadeT);

		const uint base = clusterIdx << 2;
		const uint listOffset = tCllLightIndices.Load(base) | (tCllLightIndices.Load(base + 1) << 16);
		const uint pointCount = tCllLightIndices.Load(base + 2);
		const uint spotCount = tCllLightIndices.Load(base + 3);

		[loop]
		for (uint i = 0; i < pointCount; i++)
		{
			const uint idx = tCllLightIndices.Load(listOffset + i);
			const float4 lp = tCllLightPositions.Load(idx);
			const float3 toL = lp.xyz - worldPos;
			const float dist2 = dot(toL, toL);
			if (dist2 < lp.w * lp.w)
			{
				const float3 lCol = tCllLightAttributes.Load(idx * 2) * fade;
				const float3 lAtt = tCllLightAttributes.Load(idx * 2 + 1);
				const uint lType = tCllLightExAttributes.Load(idx);
				const float invDist = rsqrt(max(dist2, 1e-6));
				const float dist = dist2 * invDist;
				const float att = (lType == 2u)
					? saturate(exp2(-dist2 * lAtt.x * 1.442695) * lAtt.y)
					: (1.0 / max(dot(lAtt, float3(1.0, dist, dist2)), 1e-6));
				EvaluateBlinnPhong(toL * invDist, lCol * att, N, V, f0, invF0, specPower, specNorm, specOcc, gb0.w, diffAccum, specAccum);
			}
		}

		const uint spotStart = listOffset + pointCount;
		[loop]
		for (uint s = 0; s < spotCount; s++)
		{
			const uint idx = tCllLightIndices.Load(spotStart + s);
			const float3 spPos = tCllSptLightAttributes.Load(idx * 5);
			const float3 spPrm = tCllSptLightAttributes.Load(idx * 5 + 4);
			const float3 toL = spPos - worldPos;
			const float dist2 = dot(toL, toL);
			if (dist2 < spPrm.x)
			{
				const float3 spDir = tCllSptLightAttributes.Load(idx * 5 + 1);
				const float3 spCol = tCllSptLightAttributes.Load(idx * 5 + 2) * fade;
				const float3 spAtt = tCllSptLightAttributes.Load(idx * 5 + 3);
				const uint sType = tCllSptLightExAttributes.Load(idx);
				const float invDist = rsqrt(max(dist2, 1e-6));
				const float3 L = toL * invDist;
				const float dist = dist2 * invDist;
				const float cone = saturate(dot(L, spDir) * spPrm.z + spPrm.y);
				const float att = (sType == 2u)
					? (saturate(exp2(-dist2 * spAtt.x * 1.442695) * spAtt.y) * cone)
					: (cone / max(dot(float3(1.0, dist, dist2), spAtt), 1e-6));
				EvaluateBlinnPhong(L, spCol * att, N, V, f0, invF0, specPower, specNorm, specOcc, gb0.w, diffAccum, specAccum);
			}
		}
	}

	const float ambWeight = gb0.w * vAmbOccRat.x + vAmbOccRat.y;
	const float3 totalDiffuseLight = gb5.rgb * ambWeight + diffAccum;
	float3 waterBody = diffuseAlbedo * totalDiffuseLight;

	// Refraction + Beer-Lambert depth absorption + surface-tension meniscus edge bending & soft shoreline blend
	float shoreEdgeBlend = 1.0;
	float3 unrefractedBg = 0.0;
	if (gb3.x > 0.0 && gb3.y > 0.0)
	{
		// Softly taper refraction reach near 0 depth so shallow water never pulls dry grass pixels across the shoreline,
		// while adding a crisp curved surface-tension refraction bend right inside the meniscus zone!
		const float refrScale = smoothstep(0.0, 5.5, waterDepth);
		const float refrDist = min(gb3.y * 8.0, waterDepth) * (0.20 + 0.80 * refrScale);
		const float3 viewToSurf = normalize(toCam);
		const float3 refrDir = normalize((float3(0.0, 1.0, 0.0) - N) * abs(gb3.x - 1.0) - viewToSurf);
		const float3 refrWorld = worldPos + refrDir * refrDist;
		const float4 rw4 = float4(refrWorld, 1.0);
		float2 refrUV = float2(dot(rw4, mRrW2T[0]), dot(rw4, mRrW2T[1])) / max(dot(rw4, mRrW2T[2]), 1e-6);
		refrUV += waterJitter / size;
		// Subtle surface-tension screen-space lens pull along the meniscus curvature
		refrUV += shoreDirScreen * (meniscusAmt * 0.0085 * smoothstep(0.0, 1.5, waterDepth));
		refrUV = clamp(refrUV, uvMargin, 1.0 - uvMargin);

		const float refrRawDepth = sDepthMap.SampleLevel(__smpsDepthMap, refrUV, 0).x;
		const float refrLinZ = 1.0 / max(saturate(vD2Z.y * refrRawDepth + vD2Z.x), 1e-6);
		const bool invalidRefr = refrLinZ < waterLinZ;
		if (invalidRefr)
			refrUV = safeScreenUV;

		unrefractedBg = sRefractionMap.SampleLevel(__smpsRefractionMap, safeScreenUV, 0).rgb;
		const float3 refrColor = sRefractionMap.SampleLevel(__smpsRefractionMap, refrUV, 0).rgb;
		const float effDepth = max((invalidRefr ? bgLinZ : refrLinZ) - waterLinZ, 0.0);
		// Clearer optical water reach (1.6x) + richer sapphire-pastel deep body so submerged stairs/ruins stay visible and DXR reflections pop
		const float trans = min(exp2(-effDepth / max(gb3.y * 1.60, 1e-4)), 1.0);
		waterBody *= lerp(float3(0.66, 0.77, 0.92), 1.0.xxx, trans);

		// Soft shoreline feather dissolves the hard polygon water-bank seam while wetting & illuminating the meniscus rim
		shoreEdgeBlend = smoothstep(0.0, 4.2, waterDepth);
		const float wetRim = meniscusBand * 0.22;
		const float3 shallowTint = refrColor * lerp(1.0.xxx, float3(0.90, 0.98, 1.06), smoothstep(0.0, 14.0, effDepth) * 0.32)
			+ (litCol[0].xyz * gb5.w + gb5.rgb) * wetRim * float3(0.30, 0.38, 0.45);

		waterBody = lerp(waterBody, shallowTint, trans);
	}

	// Physical Schlick 5th-power Fresnel transmission: keeps steep views of pool tiles & tropical water crystal-clear
	// and preserves Gust's rich sapphire/aqua color while letting grazing reflections read cleanly across lakes & pools.
	const float wOm = 1.0 - ndotv;
	const float wOm2 = wOm * wOm;
	const float wOm5 = wOm2 * wOm2 * wOm;
	const float3 wFMax = max(gloss.xxx, f0);
	const float3 waterF = saturate(lerp(max(f0, float3(0.020, 0.022, 0.025)), wFMax, wOm5));
	waterBody *= (1.0 - waterF * (0.48 * shoreEdgeBlend));

	// Feather water specular & body seamlessly into the wet bank at the exact waterline (0..4 world units)
	float3 outRgb = waterBody + specAccum * (0.25 + 0.75 * shoreEdgeBlend);
	if (gb3.x > 0.0 && gb3.y > 0.0)
	{
		// Slightly dampen dry bank albedo right at the waterline (wet rock/grass darkening) then blend seamlessly into water
		const float3 wetShore = unrefractedBg * lerp(1.0, 0.86, smoothstep(0.0, 2.5, waterDepth));
		outRgb = lerp(wetShore, outRgb, shoreEdgeBlend);
	}

	// Atmospheric scattering (exact game formula)
	const float cosTheta = dot(V, litDir[0].xyz);
	const float3 ext = min(exp2(fogDist * Scat[0].xyz), 1.0);
	const float phaseDenom = max(Scat[2].w * cosTheta + Scat[3].w, 0.0001);
	const float miePhase = pow(phaseDenom, -1.5);
	const float rayleighPhase = cosTheta * cosTheta + 1.0;
	const float3 inscatter = Scat[2].xyz * rayleighPhase + Scat[3].xyz * miePhase + Scat[1].xyz;
	outRgb = lerp(inscatter, outRgb, ext);

	return float4(max(outRgb, 0.0), 1.0);
}

#endif
