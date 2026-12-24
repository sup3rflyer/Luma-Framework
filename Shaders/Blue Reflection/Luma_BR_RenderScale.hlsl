// The depth buffer of the scene in the size of the screen, for what the game tests against it after the post processing. See "render_scale.h"

cbuffer Settings : register(b0)
{
	float2 scale; // From a pixel of the screen to one of the scene
	float2 jitter; // How far the scene was moved, in its own pixels
};

Texture2D<float> depth_buffer : register(t0);

float depth_ps(float4 pos : SV_Position) : SV_Depth
{
	uint2 size;
	depth_buffer.GetDimensions(size.x, size.y);
	return depth_buffer.Load(int3(clamp(int2(floor(pos.xy * scale + jitter)), 0, int2(size) - 1), 0));
}
