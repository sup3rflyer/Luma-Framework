// The bloom, with a soft falloff. The game's is a small blur of everything above a threshold (a 480x270 texture at 4K): a narrow halo with a clear end, around every bright spot alike.
// Ours keeps that as the core, and spreads a part of the same light further and further out, as bright daylight does. The sum of the light stays the same, so small sparks get calmer and big windows glow.
// STEP 0: halves the size, 4 times in a row. STEP 1: doubles it again, and adds the next finer layer every time. The last one has twice the size of the game's, with a smooth filter

Texture2D<float4> Finer : register(t0); // The layer to halve, or the one to add
Texture2D<float4> Coarser : register(t1); // What has been added up so far
Texture2D<float>  RoomKey : register(t2); // Optional 1x1 low-ambient room key (0 = dark corridor, 1 = sunlit/bright)
RWTexture2D<float4> Output : register(u0);
SamplerState LinearSampler : register(s0); // Clamps
cbuffer Settings : register(b0)
{
	float FinerWeight;
	float CoarserWeight;
	float ApplyRoomKey; // >0.5 on final Add step (i == 0) when RoomKey is bound
	float Pad0;
}

#if STEP == 0
// 13 taps: no flicker from small spots that move
float4 Halve(float2 uv, float2 texel)
{
	float4 sum = Finer.SampleLevel(LinearSampler, uv, 0) * 0.125;
	[unroll] for (int i = 0; i < 4; i++)
	{
		const float2 corner = float2(i & 1, i >> 1) * 2.0 - 1.0, side = i < 2 ? float2(corner.x, 0.0) : float2(0.0, corner.x);
		sum += Finer.SampleLevel(LinearSampler, uv + corner * texel, 0) * 0.125;
		sum += Finer.SampleLevel(LinearSampler, uv + corner * texel * 2.0, 0) * 0.03125;
		sum += Finer.SampleLevel(LinearSampler, uv + side * texel * 2.0, 0) * 0.0625;
	}
	return sum;
}
#else
// Cubic B-spline with 4 taps
float4 Smooth(Texture2D<float4> source, float2 uv)
{
	float2 size;
	source.GetDimensions(size.x, size.y);
	const float2 position = uv * size - 0.5, base = floor(position), f = position - base, g = 1.0 - f;
	const float2 w0 = g * g * g / 6.0, w1 = (4.0 - 6.0 * f * f + 3.0 * f * f * f) / 6.0, w3 = f * f * f / 6.0, w2 = 1.0 - w0 - w1 - w3;
	const float2 s0 = w0 + w1, s1 = w2 + w3, p0 = (base - 0.5 + w1 / s0) / size, p1 = (base + 1.5 + w3 / s1) / size;
	return (source.SampleLevel(LinearSampler, p0, 0) * s0.x + source.SampleLevel(LinearSampler, float2(p1.x, p0.y), 0) * s1.x) * s0.y
		+ (source.SampleLevel(LinearSampler, float2(p0.x, p1.y), 0) * s0.x + source.SampleLevel(LinearSampler, p1, 0) * s1.x) * s1.y;
}
#endif

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float2 size;
	Output.GetDimensions(size.x, size.y);
	if (any(id.xy >= uint2(size))) return;
	const float2 uv = (id.xy + 0.5) / size;
#if STEP == 0
	float2 finer_size;
	Finer.GetDimensions(finer_size.x, finer_size.y);
	Output[id.xy] = clamp(Halve(uv, 1.0 / finer_size), 0.0, 10000.0); // Also catches values that are not finite
#else
	float4 result = Smooth(Finer, uv) * FinerWeight + Smooth(Coarser, uv) * CoarserWeight;
	if (ApplyRoomKey > 0.5)
	{
		float key = saturate(RoomKey.Load(int3(0, 0, 0)));
		result *= lerp(0.60, 1.0, key);
	}
	Output[id.xy] = result;
#endif
}
