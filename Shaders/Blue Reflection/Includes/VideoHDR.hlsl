#ifndef BR_VIDEO_HDR_HLSL
#define BR_VIDEO_HDR_HLSL

// HDR for the pre-rendered videos (8 bit, SDR): inverse tone mapping, mild on purpose. See "video_hdr.h" for where it runs.
//  - Only what is white, or nearly white, gets brighter. Middle tones, skin and lines stay exactly at the brightness of SDR. Lit skin in these videos is nearly white too (0.9 to 0.98), so warm tones hold back, even faint ones.
//  - Every pixel is multiplied by a gain, so hue and saturation stay.
//  - The more of the picture is white, the less it gains: sparks up to 3.5x, a white screen about 1.4x.
//  - The gain is a map that is smooth in even areas and only follows real edges (a guided filter).
//    Made from each pixel alone it would show the blocks and steps of the video much more than SDR does. Only sparks on something dark are too small for the map.

cbuffer VideoSettings : register(b1)
{
	float Seconds;        // Since the last time
	float SmallGain;      // Of the smallest highlights
	float LargeGain;      // A white screen gets a little more than this
	float IgnoreAlpha;    // 1 if the game draws the video without blending
	float SceneToUIScale; // ScenePaperWhite / UIPaperWhite (UI_DRAW_TYPE == 2), 1 when equal
	float PeakScale;      // Max linear gain relative to UIPaperWhite (0.9 * PeakWhite / UIPaperWhite)
	float2 VideoPad;
}

static const uint2 ThumbSize = uint2(64, 36);
static const float FirstLevel = 0.8; // Nothing below this changes

// Encoded luminance, with a little more for colored lights
float VideoLevel(float3 encoded)
{
	const float luminance = pow(dot(pow(max(encoded, 0.0), 2.2), float3(0.2126, 0.7152, 0.0722)), 1.0 / 2.2);
	return lerp(luminance, max(encoded.r, max(encoded.g, encoded.b)), 0.3);
}

// 0 to 1, most of it only close to white
float VideoWhiteness(float3 encoded)
{
	float white = saturate((VideoLevel(encoded) - FirstLevel) / (1.0 - FirstLevel));
	white *= white;
	return white * white;
}

// How much of the gain a color gets, 0 to 1. "skin_tint": from there on it is skin. Has to be soft where the result isn't smoothed afterwards
float VideoHighlight(float3 encoded, float skin_tint = 0.012)
{
	const float warm = encoded.r - (encoded.g + encoded.b) * 0.5;
	const float skin = smoothstep(0.002, skin_tint, warm) * (1.0 - smoothstep(0.25, 0.4, warm)); // Beyond that it is fire or gold. The middle of a light has no tint at all. The paper of the ending's drawings counts as skin too, which keeps it comfortable to read
	return VideoWhiteness(encoded) * (1.0 - 0.9 * skin);
}

// "area": which share of the picture is white, 0 to 1. Skin and paper count too
float VideoGain(float area)
{
	return LargeGain + (SmallGain - LargeGain) / (1.0 + area / 0.12);
}

#endif // BR_VIDEO_HDR_HLSL
