#include "Includes/VideoHDR.hlsl"

// The light that HDR adds to a video, drawn with the same geometry as the video itself. Goes into the "highlights" of the HDR output, see "HDRHighlights.hlsl" and "hdr_output.h"

SamplerState smpl : register(s0); // The game's
SamplerState LinearClamp : register(s1);
Texture2D<float4> Video : register(t0);
Texture2D<float4> Smooth : register(t1);
Texture2D<float4> State : register(t2);
Texture2D<float4> Map : register(t3); // Highlight = x * level + y. z: how dark it is around here

#if INTERFACE != 1 // Same inputs as the game's 0x5D15CFEE (0) and 0x987DC89C (2)

float4 main(float4 pos : SV_Position0, float4 color : COLOR0, float2 uv : TEXCOORD0) : SV_Target0
{

#else // 0x639234B9

cbuffer Globals : register(b0)
{
	float HdrRangeInv;
	float fAlphaRate;
}

float4 main(float4 input : TEXCOORD0, float4 pos : SV_Position0, float2 uv : TEXCOORD1) : SV_Target0
{
	const float4 color = input * float4(HdrRangeInv.xxx, fAlphaRate);

#endif
	const float4 picture = Video.Sample(smpl, uv);
	const float3 video = picture.rgb;
#if INTERFACE == 0
	const float alpha = color.a;
#else
	const float alpha = color.a * picture.a;
#endif
	const float3 smooth_video = Smooth.Sample(smpl, uv).rgb;
	const float level = VideoLevel(smooth_video);
	const float3 map = Map.SampleLevel(LinearClamp, uv, 0).xyz;
	const float smooth_highlight = saturate(map.x * (level - 1.0) + map.y);
	const float spark = saturate(VideoHighlight(smooth_video, 0.05) * 1.5); // Solid in the middle
	const float highlight = lerp(smooth_highlight, max(smooth_highlight, spark), map.z) * smoothstep(FirstLevel, FirstLevel + 0.1, level);
	const float gain = 1.0 + (VideoGain(State.Load(int3(0, 0, 0)).x) - 1.0) * highlight;
	const float sceneScale = SceneToUIScale > 0.0 ? SceneToUIScale : 1.0;
	const float totalGain = PeakScale > 0.0 ? min(gain * sceneScale, PeakScale) : (gain * sceneScale);
	float3 light = lerp(video, smooth_video, saturate(highlight * 8.0)) * pow(max(totalGain, 0.0), 1.0 / 2.2) - video; // The same as a multiplication of the linear color
	// Half a step of a 10 bit display, so that the smooth gain stays smooth
	light += (frac(52.9829189 * frac(dot(pos.xy, float2(0.06711056, 0.00583715)))) - 0.5) / 1023.0 * saturate(highlight * 8.0);
	return float4(light * color.rgb * lerp(saturate(alpha), 1.0, IgnoreAlpha), 0.0);
}
