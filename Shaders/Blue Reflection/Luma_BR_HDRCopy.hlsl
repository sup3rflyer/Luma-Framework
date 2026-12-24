// Replaces the game's copy of the finished image to the screen when there is light above SDR white to add, see "HDRHighlights.hlsl"

SamplerState smpl : register(s0);
Texture2D<float4> image : register(t0);
Texture2D<float4> highlights : register(t1);

float4 main(float4 pos : SV_Position0, float2 uv : TEXCOORD0) : SV_Target0
{
	const float4 color = saturate(image.Sample(smpl, uv));
	return float4(max(color.rgb + highlights.Sample(smpl, uv).rgb, 0.0), 1.0);
}
