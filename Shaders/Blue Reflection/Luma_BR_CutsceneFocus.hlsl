// How far away are the characters? Only for cutscene shots without depth of field where the game doesn't know of anybody in the picture. See "cutscene_focus.h", which reads the result back.
// The stencil tells characters from the scene. Those close to the middle of the picture count more.

RWByteAddressBuffer State : register(u0);
static const uint Bins = 256, Result = Bins * 4;           // Weight by distance, then: distance in cm (0 if there is nobody), weight in that place, weight of everything
static const float Nearest = 20.0, Farthest = 6000.0;      // cm. The bins are 2.3% apart
static const float BinsPerLog = Bins / 5.70378247466;      // log(Farthest / Nearest)

cbuffer Settings : register(b0)
{
	float DepthOffset;  // 1 / distance = DepthOffset + depth * DepthScale
	float DepthScale;
	float SampleCount;
	uint CutId;
}

#if STEP == 0
Texture2D<float> Depth : register(t0);
Texture2D<uint2> Stencil : register(t1);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	uint2 size;
	Depth.GetDimensions(size.x, size.y);
	const int3 pixel = int3(id.xy * 8 + 4, 0);
	if (any(uint2(pixel.xy) >= size)) return;
	if ((Stencil.Load(pixel).g & 2) == 0) return;
	const float inverse = DepthOffset + saturate(Depth.Load(pixel)) * DepthScale;
	if (inverse <= 1.0 / Farthest || inverse >= 1.0 / Nearest) return;
	const float2 place = (float2(pixel.xy) + 0.5) / float2(size) * 2.0 - 1.0;
	const uint weight = uint(1.5 + 15.0 * exp(-2.5 * dot(place, place))); // 16 in the middle, 1 in the corners
	State.InterlockedAdd(min(uint(log(1.0 / (inverse * Nearest)) * BinsPerLog), Bins - 1) * 4, weight);
}

#elif STEP == 2
groupshared uint Weights[Bins];

[numthreads(1, 1, 1)]
void main()
{
	uint total = 0, bin;
	[loop] for (bin = 0; bin < Bins; bin++)
	{
		Weights[bin] = State.Load(bin * 4);
		total += Weights[bin];
		State.Store(bin * 4, 0);
	}
	// The distance with the most around it (7 bins, 16%). The nearer one of two that are equal
	uint best = 0, first = 0;
	for (bin = 0; bin <= Bins - 7; bin++)
	{
		uint sum = 0;
		for (uint i = 0; i < 7; i++) sum += Weights[bin + i];
		if (sum > best)
		{
			best = sum;
			first = bin;
		}
	}
	float place = 0.0;
	for (uint k = 0; k < 7; k++) place += float(Weights[first + k]) * (float(first + k) + 0.5);
	const bool seen = float(total) > SampleCount * 0.02; // As much as 0.1% of the picture in the middle, 2% in a corner
	State.Store4(Result, uint4(seen && best > 0 ? asuint(Nearest * exp(place / float(best) / BinsPerLog)) : 0, best, total, CutId));
}
#endif
