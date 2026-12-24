// Replaces 0x3CC880F7 while "Smooth Light Shafts" is on, see "light_shafts.h"
// Light shafts, first pass: the bright background that the shafts start from, at 1920x1080.
// The original takes a single texel of the 4K scene and depth per output pixel (yes or no), so thin gaps between hair strands, branches or wires switch on and off as the picture moves.
// This averages the 2x2 scene texels that the output pixel covers, with the same yes or no test for each of them. Same brightness, stable edges.

cbuffer Globals : register(b0)
{
	float4 vLightShaftNoizeParams : packoffset(c0); // Unused, as in the original
	float4 vLightShaftLightPos : packoffset(c1);    // z: depth of the light. 0 or less: no shafts
}

// Optional DLAA full-res viewport jitter in pixels (unbound -> 0 in standalone tests):
// Light shafts run AFTER DLAA (unjittered smplLightScene_Tex) while smplZ_Tex is still jittered by (+jitter.x, +jitter.y)!
cbuffer LumaShaftJitter : register(b1)
{
	float2 shaftJitter;
	float2 shaftPad;
}

SamplerState smplZ : register(s0);          // Point
SamplerState smplLightScene : register(s1); // Point
Texture2D<float4> smplZ_Tex : register(t0);
Texture2D<float4> smplLightScene_Tex : register(t1);

void main(
	float4 pos : SV_Position0,
	float2 uv : TEXCOORD0,
	out float4 outColor : SV_Target0)
{
	outColor = 0.0;
	if (0.0 < vLightShaftLightPos.z)
	{
		uint zw, zh;
		smplZ_Tex.GetDimensions(zw, zh);
		const float2 fullSize = max(float2(zw, zh), float2(1.0, 1.0));
		const float2 invFull = 1.0 / fullSize;
		const int2 zMax = max(int2(zw, zh) - 1, int2(0, 0));
		const float2 depthJitterUV = shaftJitter * invFull;
		const float thresh = vLightShaftLightPos.z;
		// Smooth 4x4 energy-conserving tent filter over the 4K depth/scene footprint (16 taps, sum of weights = 1.0):
		// uses explicit 2x2 Load() bilinear depth coverage at (tap + depthJitterUV) because smplZ is hardware POINT-filtered
		// (which otherwise snapped every Halton jitter in [-0.496, +0.496] back to the same texel, causing 15/30 Hz silhouette strobing!).
		const float2 stepUV = 0.5 * float2(ddx(uv.x), ddy(uv.y));
		static const float kOff[4] = { -1.5, -0.5, 0.5, 1.5 };
		static const float kW[4] = { 0.1875, 0.3125, 0.3125, 0.1875 };
		[unroll]
		for (int y = 0; y < 4; y++)
		{
			[unroll]
			for (int x = 0; x < 4; x++)
			{
				const float2 tap = uv + stepUV * float2(kOff[x], kOff[y]);
				const float2 zCoord = (tap + depthJitterUV) * fullSize - 0.5;
				const int2 zBase = int2(floor(zCoord));
				const float2 zFrac = zCoord - float2(zBase);
				const float z00 = smplZ_Tex.Load(int3(clamp(zBase, int2(0, 0), zMax), 0)).x;
				const float z10 = smplZ_Tex.Load(int3(clamp(zBase + int2(1, 0), int2(0, 0), zMax), 0)).x;
				const float z01 = smplZ_Tex.Load(int3(clamp(zBase + int2(0, 1), int2(0, 0), zMax), 0)).x;
				const float z11 = smplZ_Tex.Load(int3(clamp(zBase + int2(1, 1), int2(0, 0), zMax), 0)).x;
				const float cov =
					((z00 >= thresh ? 1.0 : 0.0) * (1.0 - zFrac.x) + (z10 >= thresh ? 1.0 : 0.0) * zFrac.x) * (1.0 - zFrac.y) +
					((z01 >= thresh ? 1.0 : 0.0) * (1.0 - zFrac.x) + (z11 >= thresh ? 1.0 : 0.0) * zFrac.x) * zFrac.y;
				[branch] if (cov > 0.001)
				{
					outColor += smplLightScene_Tex.SampleLevel(smplLightScene, tap, 0) * (kW[x] * kW[y] * cov);
				}
			}
		}
		// Soft 4-pixel border taper prevents a single peeking sky texel at the screen edge from strobing off-screen shafts
		const float edgePx = min(min(uv.x, 1.0 - uv.x) * fullSize.x, min(uv.y, 1.0 - uv.y) * fullSize.y);
		outColor *= smoothstep(0.0, 4.0, edgePx);
	}
}
