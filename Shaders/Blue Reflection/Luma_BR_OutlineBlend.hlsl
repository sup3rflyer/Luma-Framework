// Puts the outlines that are thinner than a pixel over the finished characters, see "character_shading.h".
// They wait here until eyes and hair are drawn: what is behind a faded line has to be there first. The depth test of this draw hides the lines that are behind something.
// When Depth of Field has a near-blurred foreground (nearBlurZ > 0), runs in two mutually exclusive passes:
//  - nearPass > 0.5 (DepthWriteMask = ALL): visible faded outlines in the near foreground (depth < nearBlurZ && color.a >= 0.25) write foreground depth so DoF blurs them cleanly.
//  - nearPass <= 0.5 (DepthWriteMask = ZERO): in-focus/far faded outlines keep read-only depth so semi-transparent lines never punch sharp holes into far-blurred backgrounds.

cbuffer Settings : register(b0)
{
	float nearBlurZ;
	float nearPass;
	float2 pad;
};

Texture2D<float4> lineColor : register(t0);  // a: opacity
Texture2D<float> lineDepth : register(t1);   // 1: no line (or copied scene depth when stencil is active)
Texture2D<uint2> lineStencil : register(t2); // y != 0: faded outline pixel written

void main(float4 position : SV_Position, out float4 color : SV_Target0, out float depth : SV_Depth)
{
	const int3 p = int3(position.xy, 0);
	uint sw, sh;
	lineStencil.GetDimensions(sw, sh);
	[branch] if (sw > 0u)
	{
		if (lineStencil.Load(p).y == 0u) discard;
		depth = lineDepth.Load(p);
	}
	else
	{
		depth = lineDepth.Load(p);
		if (depth >= 1.0) discard;
	}
	color = lineColor.Load(p);
	const bool writeNearDepth = (nearBlurZ > 0.0) && (depth < nearBlurZ) && (color.a >= 0.25);
	if (nearPass > 0.5 ? !writeNearDepth : writeNearDepth) discard;
}
