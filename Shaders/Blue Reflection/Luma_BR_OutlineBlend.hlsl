// Puts the outlines that are thinner than a pixel over the finished characters, see "character_shading.h".
// They wait here until eyes and hair are drawn: what is behind a faded line has to be there first. The depth test of this draw hides the lines that are behind something.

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
}
