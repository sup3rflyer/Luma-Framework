#include "Includes/VideoHDR.hlsl"

// Compute passes before the video is drawn, see "Includes/VideoHDR.hlsl" and "video_hdr.h"

SamplerState LinearClamp : register(s0);

#if PASS == 0 // The picture at 64x36, with the share of white in alpha

Texture2D<float4> Video : register(t0);
RWTexture2D<float4> Thumb : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= ThumbSize)) return;
	float4 sum = 0.0;
	[unroll] for (uint y = 0; y < 8; y++)
	{
		[unroll] for (uint x = 0; x < 8; x++)
		{
			const float3 color = Video.SampleLevel(LinearClamp, (id.xy + (float2(x, y) + 0.5) / 8.0) / ThumbSize, 0).rgb;
			sum += float4(color, VideoWhiteness(color));
		}
	}
	Thumb[id.xy] = sum / 64.0;
}

#elif PASS == 1 // The share of white in the whole picture, smooth over time. Starts anew at a cut

Texture2D<float4> Thumb : register(t0);
Texture2D<float4> LastThumb : register(t1);
Texture2D<float4> LastState : register(t2);
RWTexture2D<float4> State : register(u0); // x: share of white, y: 1 once it holds something

[numthreads(1, 1, 1)]
void main()
{
	float area = 0.0, change = 0.0;
	[loop] for (uint y = 0; y < ThumbSize.y; y++)
	{
		[loop] for (uint x = 0; x < ThumbSize.x; x++)
		{
			const float4 now = Thumb.Load(int3(x, y, 0));
			const float3 difference = abs(now.rgb - LastThumb.Load(int3(x, y, 0)).rgb);
			area += now.a;
			change += max(difference.r, max(difference.g, difference.b));
		}
	}
	area /= ThumbSize.x * ThumbSize.y;
	change /= ThumbSize.x * ThumbSize.y;

	const float4 last = LastState.Load(int3(0, 0, 0));
	const float cut = last.y > 0.5 && Seconds < 1.0 ? smoothstep(0.06, 0.14, change) : 1.0;
	// Gets darker quickly, and never waits while a flash fills the screen. Gets brighter again slowly
	const float follow = max(1.0 - exp(-Seconds / (area > last.x ? 0.08 : 0.7)), cut);
	State[uint2(0, 0)] = float4(max(lerp(last.x, area, follow), area - 0.08), 1.0, 0.0, 0.0);
}

#elif PASS == 2 // For the gain map, at a quarter of the resolution: level (relative to white, for precision) and highlight, and what their variance needs

Texture2D<float4> Video : register(t0);
RWTexture2D<float4> Moments : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	int2 size;
	Video.GetDimensions(size.x, size.y);
	if (any(int2(id.xy) * 4 >= size)) return;
	float4 sum = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	{
		[unroll] for (int x = 0; x < 4; x++)
		{
			const float3 color = Video.Load(int3(min(int2(id.xy) * 4 + int2(x, y), size - 1), 0)).rgb;
			const float level = VideoLevel(color) - 1.0, highlight = VideoHighlight(color);
			sum += float4(level, highlight, level * level, level * highlight);
		}
	}
	Moments[id.xy] = sum / 16.0;
}

#elif PASS <= 5 // Blur it: horizontal (3), vertical (5), and vertical with the solution (4), highlight = x * level + y, and z: how dark it is around here. Used twice, for the moments and for the solution

Texture2D<float4> Source : register(t0);
RWTexture2D<float4> Blurred : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	int2 size;
	Source.GetDimensions(size.x, size.y);
	if (any(int2(id.xy) >= size)) return;
	const int2 direction = PASS == 3 ? int2(1, 0) : int2(0, 1);
	float4 sum = 0.0;
	float weights = 0.0;
	[loop] for (int i = -8; i <= 8; i++)
	{
		const float weight = exp(-(i * i) / 24.0);
		sum += Source.Load(int3(clamp(int2(id.xy) + direction * i, 0, size - 1), 0)) * weight;
		weights += weight;
	}
	sum /= weights;
#if PASS == 4
	const float slope = max(sum.w - sum.x * sum.y, 0.0) / (max(sum.z - sum.x * sum.x, 0.0) + 0.04 * 0.04); // Differences below 0.04 are noise, blocks or soft shading
	sum = float4(slope, sum.y - slope * sum.x, smoothstep(0.3, 0.5, -sum.x), 0.0);
#endif
	Blurred[id.xy] = sum;
}

#else // The color without steps, smoothed along even areas. Horizontal (6), then vertical (7)

Texture2D<float4> Source : register(t0);
RWTexture2D<float4> Smooth : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	int2 size;
	Source.GetDimensions(size.x, size.y);
	if (any(int2(id.xy) >= size)) return;
	const float3 center = Source.Load(int3(id.xy, 0)).rgb;
	float4 sum = float4(center, 1.0);
	[branch] if (VideoLevel(center) > FirstLevel - 0.02)
	{
		const int2 direction = PASS == 6 ? int2(1, 0) : int2(0, 1);
		[loop] for (int i = -16; i <= 16; i++)
		{
			const float3 color = Source.Load(int3(clamp(int2(id.xy) + direction * i, 0, size - 1), 0)).rgb;
			const float3 difference = abs(color - center);
			const float far = max(difference.r, max(difference.g, difference.b));
			const float near = saturate(1.0 - (far * far) / (0.016 * 0.016)); // 4 steps
			sum += float4(color, 1.0) * (near * near * exp(-(i * i) / 128.0));
		}
	}
	Smooth[id.xy] = float4(sum.rgb / sum.a, 1.0);
}

#endif
