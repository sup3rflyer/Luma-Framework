// Replaces the game's copy of the finished image to the screen when there is light above SDR white to add, see "HDRHighlights.hlsl"
// Preserves signed deltas (for BT.2020 wide-gamut colors and independent UI Paper White); Luma_DisplayComposition enforces final BT.2020 gamut and peak containment.

SamplerState smpl : register(s0);
Texture2D<float4> image : register(t0);
Texture2D<float4> highlights : register(t1);

float4 main(float4 pos : SV_Position0, float2 uv : TEXCOORD0) : SV_Target0
{
	const float4 color = saturate(image.Sample(smpl, uv));
	const float3 delta = highlights.Sample(smpl, uv).rgb;
	const float3 combined = color.rgb + (isfinite(delta) ? delta : 0.0);
	return float4(combined, 1.0);
}
