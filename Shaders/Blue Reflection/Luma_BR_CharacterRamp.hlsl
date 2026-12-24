// The light color of characters, blended on the screen, see "character_shading.h".
// The game looks the color of the light up in a ramp (a row per material), by how much light a pixel gets. The first 4 to 6 of its 256 steps are a jump: on skin from neutral grey to red.
// So the soft edge of a shadow is squeezed into a thin line of color. Here the amount of light stays as it is, and only that jump is spread out:
//  - On skin ("SKIN") over "radius" units of the world, so it stays the same size on the face at every distance.
//  - On everything else over about a pixel.
// COORDINATE 1: writes the light amount of every character pixel. COORDINATE 0: writes the color of the light, which the game's shader reads at its pixel instead of from the ramp.
// COORDINATE 2 (cloth only, before the others): a copy of the normals and the gloss. Where the normal turns within a pixel, a highlight that is narrower than that sparkles: it gets as wide as the turn, and dimmer in return.
// Everything above the jump (the painted gradient, small details of the surface) keeps its value.

cbuffer _Globals : register(b0)
{
	float4 litDir[2];
	float4 litCol[2];
	float4 vEye;
	float fOccAlbScl;
	float2 IRLocalLightParam;
	float padding0;
	float4 vClstZPrm;
	int nClstPtch[2];
	float2 vFadeDist;
	int rampTexHeight;
	float2 rampCoeAdj;
	float2 rampCoordScaler;
	float2 rampCoordRange;
	float IRDFade;
	float IRAFade;
	float occThresForIRShadow;
	float IRShadowFade;
	float4 cRimTbl[16];
#if SKIN
	row_major float4x4 mTrsW2S[4];
	float4 sss[19];
	row_major float4x4 mV2W;
	row_major float4x4 mP2W;
#else
	row_major float4x4 mV2W;
	row_major float4x4 mP2W;
#endif
	float fSdmFade;
}
cbuffer Settings : register(b2)
{
	float blendRadius; // World units
	float smoothEdges; // 1: average the ramp over the pixel as well
	float2 pixelSize;
}

#if SKIN
SamplerState smplRamp : register(s4);
Texture2D<float4> ramp : register(t4);
Texture2D<float4> sDepth : register(t9);
Texture2D<float4> sGBuf0 : register(t10);
Texture2D<float4> sGBuf2 : register(t12);
Texture2D<float4> sGBuf4 : register(t14);
Texture2D<float4> sGBuf5 : register(t15);
#else
SamplerState smplRamp : register(s0);
Texture2D<float4> ramp : register(t0);
Texture2D<float4> sDepth : register(t1);
Texture2D<float4> sGBuf0 : register(t2);
Texture2D<float4> sGBuf2 : register(t4);
Texture2D<float4> sGBuf4 : register(t6);
Texture2D<float4> sGBuf5 : register(t7);
#endif
Texture2D<float4> coordinates : register(t22); // Light amount, distance, row (0: not a character)

static const float kJump = 6.5 / 256.0;   // The ramps reach their first plateau here
static const float kJumpStart = 0.5 / 256.0;

float3 DecodeNormal(float2 encoded)
{
	float3 n = float3(encoded * 2.0 - 1.0, 0.0);
	n.z = 1.0 - abs(n.x) - abs(n.y);
	if (n.z < 0.0) n.xy = (1.0 - abs(n.yx)) * (n.xy >= 0.0 ? 1.0 : -1.0);
	return normalize(n);
}

// Evaluates the game's toon ramp U coordinate for a given cast-shadow mask (rawMask for original, 1.0 for unshadowed N.L, 0.0 for full cast shadow).
float LightAmountForMask(int3 p, float useMask, out float row)
{
	const float4 gbuf2 = sGBuf2.Load(p);
	const float3 n = mul(DecodeNormal(gbuf2.xy), (float3x3)mV2W);

	const float occlusion = sGBuf0.Load(p).w;
	row = trunc(sGBuf4.Load(p).y * 255.0 + 0.5);
	const float lit = (uint(gbuf2.w * 65535.0) & 255) * 0.003922;
	const float shadow = fSdmFade * (max(useMask, lit) - useMask) + useMask;
	const float amount = min(occlusion, IRShadowFade * (shadow - 1.0) + 1.0);

	const float3 luma = float3(0.299, 0.587, 0.114);
	float2 strength = float2(dot(luma, litCol[0].rgb), dot(luma, litCol[1].rgb));
	strength = rampCoeAdj * (1.0 - strength) + strength;
	const float2 facing = float2(dot(n, -litDir[0].xyz), dot(n, -litDir[1].xyz)) * 0.5 + 0.5;
	const float2 light = saturate(strength * facing) * rampCoordScaler;
	const float u = min(max(max(amount * light.x, light.y), rampCoordRange.x), rampCoordRange.y);
	return occlusion < occThresForIRShadow ? occlusion * rampCoordRange.x : u;
}

float LightAmount(int3 p, out float row)
{
	return LightAmountForMask(p, sGBuf5.Load(p).w, row);
}

float3 Ramp(float u, float row)
{
	return ramp.SampleLevel(smplRamp, float2(u, (row - 0.5) / float(rampTexHeight)), 0).rgb;
}

// How far below the plateau: 1 at the start of the ramp, 0 from "kJump" on
float Jump(float u) { return saturate((kJump - u) / (kJump - kJumpStart)); }
// Its average between two light amounts with a straight slope between them
float JumpIntegral(float u)
{
	const float x = clamp(u, kJumpStart, kJump) - kJumpStart, range = kJump - kJumpStart;
	return min(u, kJumpStart) + x - x * x / (2.0 * range);
}
float JumpAverage(float a, float b)
{
	return abs(a - b) < 0.0002 ? Jump((a + b) * 0.5) : (JumpIntegral(a) - JumpIntegral(b)) / (a - b);
}

float LinearDepth(float depth) { return 1.0 / abs(depth * vClstZPrm.x + vClstZPrm.y); }

#if COORDINATE == 2
// The mean square of the change of the normal to both neighbors, as far as they are on the same surface
float3 Change(int3 p, int2 direction, float3 center, float z, float row, out float square)
{
	float3 sum = 0.0;
	float count = 0.0;
	square = 0.0;
	for (int side = -1; side <= 1; side += 2)
	{
		const int3 tap = p + int3(direction * side, 0);
		if (abs(LinearDepth(sDepth.Load(tap).x) - z) > z * 0.004 || trunc(sGBuf4.Load(tap).y * 255.0 + 0.5) != row) continue;
		const float3 change = (DecodeNormal(sGBuf2.Load(tap).xy) - center) * side;
		sum += change;
		square += dot(change, change);
		count += 1.0;
	}
	square /= max(count, 1.0);
	return sum / max(count, 1.0);
}

float4 main(float4 position : SV_Position) : SV_Target0
{
	const int3 p = int3(position.xy, 0);
	float4 gbuf2 = sGBuf2.Load(p);
	const float depth = sDepth.Load(p).x;
	const float row = trunc(sGBuf4.Load(p).y * 255.0 + 0.5);
	if (depth == 1.0 || row == 0.0) return gbuf2;
	const float3 center = DecodeNormal(gbuf2.xy);
	const float z = LinearDepth(depth);
	float xx, yy;
	const float3 dx = Change(p, int2(1, 0), center, z, row, xx), dy = Change(p, int2(0, 1), center, z, row, yy);
	// The game's highlight is dot(n, h) ^ power, about a Gaussian with the variance 1 / power, and gets brighter with the power. The pixel (a Gaussian too, half a pixel wide) adds a quarter of the squared change.
	// One power can't be wide in a single direction: the geometric mean of both directions keeps the brightness in the middle right.
	const uint bits = uint(gbuf2.w * 65535.0 + 0.5); // Only the upper byte is the gloss, the lower one is something else
	const float power = exp2(gbuf2.w * 10.0 + 1.0), a = min(xx * 0.25, 0.18) * power, b = min(yy * 0.25, 0.18) * power, ab = dot(dx, dy) * 0.25 * power;
	const float widening = (1.0 + a) * (1.0 + b) - min(ab * ab, a * b);
	const uint gloss = uint(max(float(bits >> 8) - 0.05 * 256.0 * log2(widening) + 0.5, 0.0));
	gbuf2.w = float((gloss << 8) | (bits & 255)) / 65535.0;
	return gbuf2;
}
#elif COORDINATE == 1
float4 main(float4 position : SV_Position) : SV_Target0
{
	const int3 p = int3(position.xy, 0);
	const float depth = sDepth.Load(p).x;
	if (depth == 1.0) discard;
	float row;
	const float u = LightAmount(p, row);
	return float4(u, LinearDepth(depth), row, 1.0);
}
#else
#if SKIN
// Precomputed 12-ray unit directions at (ray + 0.25) * 2*pi / 12 and 4-ring Gaussian weights exp(-2.5 * inner^2) - exp(-2.5 * outer^2)
static const float2 kRayDir12[12] =
{
	float2( 0.99144486,  0.13052619),
	float2( 0.79335334,  0.60876143),
	float2( 0.38268343,  0.92387953),
	float2(-0.13052619,  0.99144486),
	float2(-0.60876143,  0.79335334),
	float2(-0.92387953,  0.38268343),
	float2(-0.99144486, -0.13052619),
	float2(-0.79335334, -0.60876143),
	float2(-0.38268343, -0.92387953),
	float2( 0.13052619, -0.99144486),
	float2( 0.60876143, -0.79335334),
	float2( 0.92387953, -0.38268343)
};
static const float kRingW[4]    = { 0.14465467, 0.32008390, 0.29020089, 0.16297554 };
static const float kRingRemW[4] = { 0.91791500, 0.77326033, 0.45317643, 0.16297554 };
static const float kRingInvSum12 = 1.0 / 11.01498002;
#endif
static const float2 kRayDir4[4] = { float2(1.0, 0.0), float2(0.0, 1.0), float2(-1.0, 0.0), float2(0.0, -1.0) };

float4 main(float4 position : SV_Position) : SV_Target0
{
	const int3 p = int3(position.xy, 0);
	const float depth = sDepth.Load(p).x;
	const float4 center = coordinates.Load(p);
	const float u = center.x;
	const float row = center.z;
	const float3 original = Ramp(u, row);
	if (depth == 1.0 || row == 0.0) return float4(original, 1.0);
	float3 color = original;

	const float3 plateau = Ramp(kJump, row);
	const float3 jump = Ramp(0.0, row) - plateau;

	// Size of a pixel in the world at this distance
	const float2 ndc = position.xy * pixelSize * float2(2.0, -2.0) + float2(-1.0, 1.0);
	const float w = mul(float4(ndc, depth, 1.0), mP2W).w;
	const float pixel = length(mP2W[0].xyz / w) * 2.0 * pixelSize.x;
#if SKIN
	const float radius = max(blendRadius / pixel, 1.0);
#else
	const float radius = 1.0;
#endif

	// Straight lines outwards. The light amount is smooth, so a few points on each are enough: the jump in between is calculated
	const float zLimit = max(radius * pixel * 2.0, center.y * 0.004);
	float sum = 0.0;
#if SKIN
	[branch] if (radius > 2.0)
	{
		[loop] for (int ray = 0; ray < 12; ray++)
		{
			const float2 direction = kRayDir12[ray];
			float last = u;
			[unroll] for (int i = 0; i < 4; i++)
			{
				const float outer = float(i + 1) * 0.25;
				const float4 tap = coordinates.Load(int3(position.xy + direction * max(outer * radius, 1.0), 0));
				if (tap.z != row || abs(tap.y - center.y) > zLimit)
				{
					sum += Jump(last) * kRingRemW[i];
					break;
				}
				sum += JumpAverage(last, tap.x) * kRingW[i];
				last = tap.x;
			}
		}
		color += (sum * kRingInvSum12 - Jump(u)) * jump;
	}
	else
	{
		[unroll] for (int ray = 0; ray < 4; ray++)
		{
			const float4 tap = coordinates.Load(int3(position.xy + kRayDir4[ray] * max(radius, 1.0), 0));
			const bool blocked = tap.z != row || abs(tap.y - center.y) > zLimit;
			const float next = blocked ? u : lerp(u, tap.x, 0.75);
			sum += JumpAverage(u, next);
		}
		color += (sum * 0.25 - Jump(u)) * jump;
	}
#else
	[unroll] for (int ray = 0; ray < 4; ray++)
	{
		const float4 tap = coordinates.Load(int3(position.xy + kRayDir4[ray], 0));
		const bool blocked = tap.z != row || abs(tap.y - center.y) > zLimit;
		const float next = blocked ? u : lerp(u, tap.x, 0.75);
		sum += JumpAverage(u, next);
	}
	color += (sum * 0.25 - Jump(u)) * jump;
#endif

	[branch] if (smoothEdges > 0.0)
	{
		// The rest of the ramp over the area of this pixel, towards neighbours of the same material and distance
		const float zTol = center.y * 0.004;
		static const int2 kNbrOff[4] = { int2(-1, 0), int2(1, 0), int2(0, -1), int2(0, 1) };
		float nextU[4];
		bool anyDiff = false;
		[unroll] for (int i = 0; i < 4; i++)
		{
			const float4 tap = coordinates.Load(p + int3(kNbrOff[i], 0));
			const float next = (tap.z != row || abs(tap.y - center.y) > zTol) ? u : tap.x;
			nextU[i] = next;
			if (abs(next - u) >= 1e-4)
				anyDiff = true;
		}
		[branch] if (anyDiff)
		{
			const float upper = max(u, kJump);
			float3 average = 0.0;
			[unroll] for (int i = 0; i < 4; i++)
			{
				average += Ramp(max(lerp(u, nextU[i], 0.17), kJump), row) + Ramp(max(lerp(u, nextU[i], 0.5), kJump), row);
			}
			color += average * 0.125 - Ramp(upper, row);
		}
	}

#if !SKIN
	// Preserve soft distance-blurred cast-shadow penumbras (e.g. classroom tree leaves & window blinds) on cloth!
	// Because the anime toon ramp jumps from shadow to lit inside U=[0..0.025], multiplying a soft shadowMask (0.04..0.96)
	// directly into U crushes a 20-pixel soft penumbra back into a 1-pixel binary edge.
	// Where the shadow mask is strictly inside a soft penumbra (0 < rawMask < 1), smoothly interpolate between the authored
	// shadowed ramp color (mask=0) and the cel-shaded lit color (mask=1), keeping N.L terminators and fully lit/shadowed pixels identical!
	// (Skin uses the world-space radial SoftSkinEdges blend above so its warm peach/red terminator stays exact.)
	const float rawMask = sGBuf5.Load(p).w;
	if (rawMask > 0.004 && rawMask < 0.996)
	{
		float rowUnused;
		const float uLit = LightAmountForMask(p, 1.0, rowUnused);
		const float uDark = LightAmountForMask(p, 0.0, rowUnused);
		if (uLit > uDark + 1e-4)
		{
			const float3 litColor = Ramp(uLit, row);
			const float3 darkColor = Ramp(uDark, row);
			const float litFlag = (uint(sGBuf2.Load(p).w * 65535.0) & 255) * 0.003922;
			const float shadowEff = fSdmFade * (max(rawMask, litFlag) - rawMask) + rawMask;
			const float vis = saturate(IRShadowFade * (shadowEff - 1.0) + 1.0);
			const float3 softPenumbra = lerp(darkColor, litColor, vis);
			const float penumbraWeight = smoothstep(0.004, 0.08, rawMask) * (1.0 - smoothstep(0.92, 0.996, rawMask));
			color = lerp(color, softPenumbra, penumbraWeight);
		}
	}
#endif
	return float4(color, 1.0);
}
#endif
