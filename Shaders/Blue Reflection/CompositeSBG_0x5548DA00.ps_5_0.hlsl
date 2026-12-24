#include "Includes/Common.hlsl"
#include "Includes/KIDSToneCurve.hlsl"

// "PostEffectSimHDRAndDOF_sbg", alternative last pass: tonemaps the scene and the effects separately, with a background layer in between.
// Same math as the original shader, see "KIDSEncode()" for the only difference.

cbuffer Globals : register(b0)
{
	float4 Params : packoffset(c0); // x: white, z: tone curve type, w: gamma
}

SamplerState smplScene : register(s0);
SamplerState smplEffectScene : register(s1);
SamplerState smplSBGScene : register(s2);
Texture2D<float4> smplScene_Tex : register(t0);
Texture2D<float4> smplEffectScene_Tex : register(t1);
Texture2D<float4> smplSBGScene_Tex : register(t2);

void main(
	float4 pos : SV_Position0,
	float2 uv : TEXCOORD0,
	out float4 outColor : SV_Target0)
{
	const float4 scene = smplScene_Tex.Sample(smplScene, uv);
	const float4 effects = smplEffectScene_Tex.Sample(smplEffectScene, uv);

	float3 color = KIDSEncode(KIDSToneCurve(scene.rgb, Params.x, Params.z), Params.w);
	color += smplSBGScene_Tex.Sample(smplSBGScene, uv).rgb * scene.a;
	color = color * effects.a + KIDSEncode(KIDSToneCurve(effects.rgb, Params.x, Params.z), Params.w);

	outColor = saturate(float4(color, scene.a));
}
