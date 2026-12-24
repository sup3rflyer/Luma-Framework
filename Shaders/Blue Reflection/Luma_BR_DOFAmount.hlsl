// Replaces 0xA13896DC (PostEffectSimHDRAndDOF CoC pass) when Adaptive Depth of Field is enabled.
// Adapts the game's authored 1D depth-to-CoC table to camera pitch:
//  - Biased around normal third-person gameplay pitch (~10-16 deg angled slightly toward the floor) so standard walking stays clear & natural.
//  - Looking level / upward far ahead opens distant vistas even more cleanly.
//  - Looking steeply downward pulls focus gently closer without blowing out into heavy soup.
//  - Uses a logarithmic blur compression curve so CoC rolls off smoothly instead of slamming to excessive max blur.

SamplerState smplScene : register(s0);
SamplerState smplZ : register(s1);
SamplerState smplWeight : register(s2);

Texture2D<float4> smplScene_Tex : register(t0);
Texture2D<float4> smplZ_Tex : register(t1);
Texture2D<float4> smplWeight_Tex : register(t2);

cbuffer AdaptiveDOFSettings : register(b0)
{
	float pitchDown;       // Smoothed camera mV2W[2].y: ~0.14-0.25 normal walking (8-15 deg down), <= 0 looking up, > 0.35 looking steeply down
	float commonBlend;     // 0 = Real World, 1 = The Common
	float adaptiveStrength;// 0..1 overall adaptive modulation strength
	float pad;
}

// Smooth logarithmic roll-off: preserves gentle near-focus onset while compressing excessive max blur cleanly
float LogCompress(float x, float curve, float maxOut)
{
	const float n = log2(1.0 + curve * saturate(x)) / log2(1.0 + curve);
	return min(n * maxOut, maxOut);
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target0
{
	const float depth = smplZ_Tex.Sample(smplZ, uv).x;
	const float3 scene = smplScene_Tex.Sample(smplScene, uv).rgb;

	// Base CoC encoded by game: 0.5 = sharp, > 0.5 = far blur (up to 1.0), < 0.5 = near blur (down to 0.0)
	const float baseW = smplWeight_Tex.Sample(smplWeight, float2(depth, 0.5)).a;
	const float safeStrength = isfinite(adaptiveStrength) ? saturate(adaptiveStrength) : 0.0;
	if (safeStrength <= 0.001)
		return float4(scene, baseW);

	const float safePitch = isfinite(pitchDown) ? clamp(pitchDown, -1.0, 1.0) : 0.24;
	const float safeCommon = isfinite(commonBlend) ? saturate(commonBlend) : 0.0;

	// Biased around natural gameplay pitch (~12-16 deg angled slightly toward the floor, pitchDown ~ 0.20..0.28):
	//  - lookingFar stays high throughout normal walking angles (0.14..0.25) and looking level/up
	//  - lookingClose only engages when tilting noticeably further down toward the floor/feet (> 20 deg, pitchDown > 0.34)
	const float lookingFar   = 1.0 - smoothstep(0.18, 0.38, safePitch);
	const float lookingClose = smoothstep(0.32, 0.62, safePitch);

	// Stronger adaptation in The Common (expansive vistas + close flowers), balanced in Real World
	const float areaWeight = lerp(0.65, 1.0, safeCommon) * safeStrength;

	// Shift depth lookup outward gently when looking ahead/normal walking, or slightly closer when looking steeply down
	// Keep The Common's shift subtle so distant vistas retain a natural Kishida blur like the original game.
	const float invZ = max(1.0 - depth, 1e-5);
	const float distScale = 1.0 + lookingFar * lerp(0.30, 0.16, safeCommon) * areaWeight - lookingClose * 0.18 * areaWeight;
	const float shiftedDepth = saturate(1.0 - invZ * distScale);
	const float shiftedW = smplWeight_Tex.Sample(smplWeight, float2(shiftedDepth, 0.5)).a;

	// Apply gentle logarithmic blur compression around sharp center (0.5) so max blur never gets overly soupy,
	// while guaranteeing The Common always preserves a visible distant DoF blur floor whenever the original game authored DoF.
	const float centered = shiftedW - 0.5;
	float coc = shiftedW;
	if (centered > 0.0)
	{
		const float mag = saturate(centered * 2.0); // 0..1 normalized far blur
		// Real World: 0.56 (looking far) .. 0.68 (normal/steep). Common: 0.72 (looking far) .. 0.82 (normal/steep).
		const float farCap = lerp(lerp(0.68, 0.82, safeCommon), lerp(0.56, 0.72, safeCommon), lookingFar * areaWeight)
		                   * lerp(1.0, 1.08, lookingClose * areaWeight);
		const float compressed = LogCompress(mag, 2.2, min(farCap, 0.86));
		coc = saturate(0.5 + compressed * 0.5);
		// Never crush authored distant DoF down to zero: keep at least 55% (Real World) / 70% (Common) of the game's base blur floor
		const float baseMag = saturate((baseW - 0.5) * 2.0);
		const float minMag = baseMag * lerp(0.55, 0.70, safeCommon);
		coc = max(coc, saturate(0.5 + minMag * 0.5));
	}
	else if (centered < 0.0)
	{
		const float mag = saturate(-centered * 2.0); // 0..1 normalized near blur
		const float nearCap = lerp(0.68, 0.54, lookingFar * areaWeight)
		                    * lerp(1.0, 1.06, lookingClose * areaWeight);
		const float compressed = LogCompress(mag, 2.4, min(nearCap, 0.76));
		coc = saturate(0.5 - compressed * 0.5);
	}

	// If the game's authored curve has zero DoF (baseW ~ 0.5 everywhere), stay faithful and never invent blur
	const float hasDoF = smoothstep(0.002, 0.02, abs(baseW - 0.5) + abs(shiftedW - 0.5));
	const float finalW = lerp(baseW, coc, hasDoF);
	return float4(scene, finalW);
}
