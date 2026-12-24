#include "Includes/Common.hlsl"

// For HDR: the light that surfaces give off by themselves (crystals, corals, leaves and signs of the Heartscape). The artists paint it into emission textures, and the GBuffer carries it as it is.

#if defined(CAPTURE)

// With the geometry, stencil, textures and constants of the game's deferred lighting ("ds-cll"), so on exactly the surfaces that it lights.
// Output: the share of emission in the color that the game's shader writes (same math), and how near the pixel is
cbuffer Globals : register(b0)
{
	float fOccAlbScl : packoffset(c5.x);
	float emScl : packoffset(c5.y);
}

Texture2D<float4> sDepth : register(t4);
Texture2D<float4> sGBuf0 : register(t5);
Texture2D<float4> sGBuf1 : register(t6);
Texture2D<float4> sGBuf3 : register(t8);

float4 main(float4 pos : SV_Position) : SV_Target0
{
	const int3 pixel = int3(pos.xy, 0);
	const float4 specular = sGBuf1.Load(pixel);
	if ((uint(specular.a * 255.0 + 0.5) & 1) == 0) discard; // Not an emissive material
	const float4 packed = sGBuf3.Load(pixel);
	float3 light = packed.rgb * packed.a * 32.0;
	if (emScl >= 0.0) light *= sGBuf0.Load(pixel).rgb * (1.0 - specular.rgb);
	return float4(light, 1.0 - sDepth.Load(pixel).x);
}

#else

// Right before the final composite: drops what has been covered since (hair, outlines, sheer cloth), and softens the edges to about the anti aliasing of the scene. The composite limits it to the color of the scene as well.
Texture2D<float4> emission : register(t0); // With the fog of the scene
Texture2D<float4> smplZ_Tex : register(t1); // The composite's
Texture2D<float> smplAdaptedLumCur_Tex : register(t3); // The composite's
Texture2D<float4> surface : register(t4); // Alpha: how near the surface was
SamplerState linearSampler : register(s0); // Only for its address mode, "Gather" doesn't filter

// The highest alpha of the pixels "first" and "first + 1", or of what they are clamped to
float HighestAlpha(int2 first, int2 size)
{
	const int2 corner = clamp(first, 0, max(size - 2, 0)); // Both stay inside, so no address mode matters. Next to the border it reads one more pixel than needed
	const float4 alpha = surface.GatherAlpha(linearSampler, float2(corner + 1) / size);
	return max(max(alpha.x, alpha.y), max(alpha.z, alpha.w));
}

float4 main(float4 pos : SV_Position) : SV_Target0
{
	const float2 jitter = float2(LumaData.GameData.JitterX, LumaData.GameData.JitterY); // DLAA takes it out of the scene. 0 without it, then the weights are 0.25, 0.5, 0.25 and 0
	const int2 first = jitter < 0.0 ? -2 : -1;
	int2 size;
	emission.GetDimensions(size.x, size.y);
	// Nothing glows in most of the picture: 4 reads instead of 32 or more
	const int2 start = int2(pos.xy) + first;
	const float highest = max(max(HighestAlpha(start, size), HighestAlpha(start + int2(2, 0), size)), max(HighestAlpha(start + int2(0, 2), size), HighestAlpha(start + 2, size)));
	[branch] if (highest <= 0.0) return float4(0.0, 0.0, 0.0, 1.0);
	float3 sum = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			const int2 offset = first + int2(x, y);
			const float2 weights = max(0.5 - 0.25 * abs(offset - jitter), 0.0);
			const int3 pixel = int3(clamp(int2(pos.xy) + offset, 0, size - 1), 0);
			const float near = surface.Load(pixel).a;
			if (near > 0.0 && abs(1.0 - smplZ_Tex.Load(pixel).x - near) < near * 0.01)
				sum += max(emission.Load(pixel).rgb, 0.0) * weights.x * weights.y;
		}
	}
	return float4(sum * smplAdaptedLumCur_Tex.Load(0), 1.0);
}

#endif
