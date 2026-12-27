// Where every pixel of the scene was in the last frame, for DLSS and FSR. See "dlaa.h"

#if AMOUNT
#include "Includes/DepthOfField.hlsl"
#endif

cbuffer Settings : register(b0)
{
	row_major float4x4 reproject; // From the screen of this frame to the one of the last frame
	float2 size;
	float2 jitter; // How far the geometry of this frame was moved, in pixels
	float infinity; // Depth of something infinitely far away
	float has_history; // 0 after a cut
	float has_dyn; // >0.5 when DXR dynamic-influence mask is bound at t5
	float prev_infinity; // Previous frame's infinity (matches prevNdc.z and prev_flat_depth across zNear steps)
	float2 prev_jitter; // Previous frame's viewport jitter in pixels (matches prev_flat_depth storage)
	float2 output_size; // Of the finished picture. The same as "size", unless the scene is smaller ("UPSCALE")
	float2 scale;       // size / output_size
	float dof_scale;    // >0 when SteadyFocus runs on DoF CoC (0 for backdrop coverage mask)
	float has_faded_lines; // 0: none, 1: depth-only faded outline buffer (t8/t10), 2: depth+stencil faded outline buffer (t8/t9/t10)
};

cbuffer Object : register(b1)
{
	uint current_first;
	uint previous_first;
};

Texture2D<float> depth_buffer : register(t0);
Texture2D<float4> image : register(t0);
Buffer<float4> current_vertices : register(t0); // Positions on the screen, three for each triangle
Buffer<float4> previous_vertices : register(t1);
Texture2D<float> prev_flat_depth : register(t4);
Texture2D<float2> dxr_dyn_mask : register(t5);
Texture2D<float> scalar_mask : register(t6);
Texture2D<float> outline_depth : register(t8);
Texture2D<uint2> outline_stencil : register(t9);
Texture2D<float4> outline_color : register(t10);
SamplerState smpl : register(s0);

// Returns the faded SteadyOutlines depth when a visible faded character outline sits in front of scene_depth,
// so faded outlines (drawn with DepthWriteMask=ZERO to preserve far DoF) still receive exact character depth & motion vectors.
float SceneOrOutlineDepth(int3 p, float scene_depth)
{
	float result = scene_depth;
	[branch] if (has_faded_lines > 0.5)
	{
		const float ld = outline_depth.Load(p);
		const bool written = (has_faded_lines > 1.5) ? (outline_stencil.Load(p).y != 0u) : (ld < 1.0);
		if (written && ld <= scene_depth && outline_color.Load(p).a >= 0.05)
			result = ld;
	}
	return result;
}

// In pixels, from where it is now to where it was
float2 GetVelocity(float2 current, float2 previous)
{
	const float2 velocity = (previous - current) * float2(0.5, -0.5) * size;
	return clamp(velocity, -16384.0, 16384.0);
}

// The graphics card leaves out the last column and row when the viewport was moved to the left or up. The ones next to them stand in
int3 Inside(float2 pos)
{
	return int3(min(pos, size - 1.0 - float2(jitter < 0.0)), 0);
}

// No negative, NaN or infinite light: one such pixel would spread through DLSS and its history. The limit is the largest number that the scene's format can hold
float3 FiniteColor(float3 color)
{
	return min(max(color, 0.0), 65504.0);
}

float4 edge_ps(float4 pos : SV_Position) : SV_Target0
{
	return float4(FiniteColor(image.Load(Inside(pos.xy)).rgb), 1.0);
}

// Computes localized R8_UNORM reactivity/clamp mask (disocclusion + DXR character influence) from a previous clip-space position.
float ComputeBiasMask(float2 posXY, float4 previous)
{
	if (has_history <= 0.5 || previous.w <= 0.0)
		return 0.0;
	const float3 prevNdc = previous.xyz / previous.w;
	const float2 prevUV = prevNdc.xy * float2(0.5, -0.5) + 0.5;
	float disocc = 0.0;
	if (all(prevUV > 0.001) && all(prevUV < 0.999))
	{
		const int2 maxP = int2(size) - 1;
		const float2 pPx = prevUV * size - 0.5 + prev_jitter;
		const int2 b = int2(floor(pPx));
		const float z00 = prev_flat_depth.Load(int3(clamp(b, 0, maxP), 0));
		const float z10 = prev_flat_depth.Load(int3(clamp(b + int2(1, 0), 0, maxP), 0));
		const float z01 = prev_flat_depth.Load(int3(clamp(b + int2(0, 1), 0, maxP), 0));
		const float z11 = prev_flat_depth.Load(int3(clamp(b + int2(1, 1), 0, maxP), 0));
		const float storedZ = max(max(z00, z10), max(z01, z11)); // Farthest of 2x2 taps
		const float r = (prev_infinity - prevNdc.z) / max(prev_infinity - storedZ, 1e-6);
		disocc = smoothstep(0.02, 0.06, 1.0 - r);
	}
	else
	{
		disocc = 1.0;
	}
	const float dyn = (has_dyn > 0.5) ? dxr_dyn_mask.SampleLevel(smpl, posXY / size, 0).r : 0.0;
	return saturate(0.65 * max(disocc, 0.50 * dyn));
}

// Everything that stands still: it only moves with the camera.
// Also computes a localized R8_UNORM reactivity/clamp mask (disocclusion + DXR character influence) in SV_Target2.
void world_ps(float4 pos : SV_Position, out float2 velocity : SV_Target0, out float depth : SV_Target1, out float bias_mask : SV_Target2)
{
	const int3 p = Inside(pos.xy);
	depth = SceneOrOutlineDepth(p, depth_buffer.Load(p));
	const float2 current = ((pos.xy - jitter) / size * 2.0 - 1.0) * float2(1.0, -1.0);
	const float4 previous = mul(float4(current, depth < 1.0 ? depth : infinity, 1.0), reproject); // The sky is where nothing was drawn
	velocity = previous.w > 0.0 ? GetVelocity(current, previous.xy / previous.w) : 0.0;
	bias_mask = (depth < 0.99999) ? ComputeBiasMask(pos.xy, previous) : 0.0;
}

// Everything that moves itself
void object_vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float4 current : CURRENT, out float4 previous : PREVIOUS)
{
	current = current_vertices[current_first + id];
	previous = previous_vertices[previous_first + id];
	pos = current;
}

void object_ps(float4 pos : SV_Position, float4 current : CURRENT, float4 previous : PREVIOUS, out float2 velocity : SV_Target0, out float bias_mask : SV_Target1)
{
	// Only what can be seen, which also leaves out the holes of textures. The distance is 1 / (infinity - depth), this allows 0.05% of it
	const int3 p = int3(pos.xy, 0);
	const float depth = SceneOrOutlineDepth(p, depth_buffer.Load(p));
	if (abs(pos.z - depth) > (infinity - depth) * 0.0005 + 0.0000002 || previous.w <= 0.0) discard;
	velocity = GetVelocity(current.xy / current.w, previous.xy / previous.w);
	bias_mask = (depth < 0.99999) ? ComputeBiasMask(pos.xy, previous) : 0.0;
}

// Pictures that the game made with the moved depth buffer, but that DLSS doesn't see: the effects layer, and how much every pixel is out of focus.
// Where something stands in front of something else they wobble by the jitter. Only there, they become the average of the last frames.
Texture2D<float4> history : register(t1);
Texture2D<float> flat_depth : register(t2);
Texture2D<float2> motion : register(t3);

// With UPSCALE the picture is larger than the depth buffer
#if UPSCALE
#define PICTURE_SIZE output_size
#else
#define PICTURE_SIZE size
#endif

// Catmull-Rom: a picture that is read between its pixels again and again stays sharp. The corners hardly count and are left out
float4 SampleHistory(float2 position)
{
	const float2 center = floor(position - 0.5) + 0.5;
	const float2 f = position - center;
	const float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	const float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	const float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	const float2 w3 = f * f * (-0.5 + 0.5 * f);
	const float2 w12 = w1 + w2;
	const float2 p0 = (center - 1.0) / PICTURE_SIZE, p3 = (center + 2.0) / PICTURE_SIZE, p12 = (center + w2 / w12) / PICTURE_SIZE;
	float4 sum = history.SampleLevel(smpl, p12, 0) * (w12.x * w12.y);
	sum += history.SampleLevel(smpl, float2(p0.x, p12.y), 0) * (w0.x * w12.y);
	sum += history.SampleLevel(smpl, float2(p3.x, p12.y), 0) * (w3.x * w12.y);
	sum += history.SampleLevel(smpl, float2(p12.x, p0.y), 0) * (w12.x * w0.y);
	sum += history.SampleLevel(smpl, float2(p12.x, p3.y), 0) * (w12.x * w3.y);
	return sum / (w12.x * w12.y + (w0.x + w3.x) * w12.y + w12.x * (w0.y + w3.y));
}

float4 Steady(float2 pos)
{
#if UPSCALE
	const float2 pixel_size = 1.0 / scale; // One of the depth buffer has this many of the picture
	const int2 neighbor = int2(round(pixel_size));
	const int2 pixel = int2(min(pos, output_size - 1.0 - float2(jitter < 0.0) * ceil(pixel_size)));
	const int2 depth_pixel = min(int2((pixel + 0.5) * scale), int2(size) - 1);
#else
	const float2 pixel_size = 1.0;
	const int2 neighbor = 1;
	const int2 pixel = Inside(pos).xy;
	const int2 depth_pixel = pixel;
#endif
	const float4 now = image.Load(int3(pixel, 0));
#if AMOUNT
	float4 result = float4(now.a, now.a, 0.0, now.a);
#else
	float4 result = now;
#endif
	[branch] if (has_history != 0.0)
	{
		const int2 max_coord = int2(size) - 1;
		// 4x GatherRed with clamp sampler s0 covers the exact 3x3 flat_depth neighborhood
		// (replacing 9 scalar Load instructions and deferring front_pixel lookup to edge pixels only).
		// At uv = float2(pixel) / size, GatherRed fetches: w=(-1,-1), z=(0,-1), x=(-1,0), y=(0,0).
		const float2 base_uv = float2(depth_pixel) / size;
		const float4 g0 = flat_depth.GatherRed(smpl, base_uv);
		const float4 g1 = flat_depth.GatherRed(smpl, base_uv, int2(1, 0));
		const float4 g2 = flat_depth.GatherRed(smpl, base_uv, int2(0, 1));
		const float4 g3 = flat_depth.GatherRed(smpl, base_uv, int2(1, 1));

		const float4 dmin4 = min(min(g0, g1), min(g2, g3));
		const float4 dmax4 = max(max(g0, g1), max(g2, g3));
		const float front = min(min(dmin4.x, dmin4.y), min(dmin4.z, dmin4.w));
		const float back = max(max(dmax4.x, dmax4.y), max(dmax4.z, dmax4.w));

		[branch] if ((infinity - front) >= (infinity - back) * 1.02) // Only where distances differ by at least 2%
		{
			int2 front_offset = int2(1, 1);
			if (g0.w == front)      front_offset = int2(-1, -1);
			else if (g0.z == front) front_offset = int2( 0, -1);
			else if (g1.z == front) front_offset = int2( 1, -1);
			else if (g0.x == front) front_offset = int2(-1,  0);
			else if (g0.y == front) front_offset = int2( 0,  0);
			else if (g1.y == front) front_offset = int2( 1,  0);
			else if (g2.x == front) front_offset = int2(-1,  1);
			else if (g2.y == front) front_offset = int2( 0,  1);
			const int2 front_pixel = clamp(depth_pixel + front_offset, 0, max_coord);

			const float2 velocity = motion.Load(int3(front_pixel, 0));
			const float2 before = pixel + 0.5 + velocity * pixel_size;
			[branch] if (all(before >= 0.5) && all(before <= PICTURE_SIZE - 0.5))
			{
				float4 low = now, high = now;
				[unroll] for (int ny = -1; ny <= 1; ny++)
				{
					[unroll] for (int nx = -1; nx <= 1; nx++)
					{
						if (nx == 0 && ny == 0)
							continue;
						const int2 other = clamp(pixel + int2(nx, ny) * neighbor, 0, int2(PICTURE_SIZE) - 1);
						const float4 value = image.Load(int3(other, 0));
						low = min(low, value);
						high = max(high, value);
					}
				}

				float4 old = SampleHistory(before);
#if AMOUNT
				old = old.r;
#endif
				const float4 blended = lerp(now, clamp(old, low, high), 0.9 / (1.0 + dot(velocity, velocity) * 0.05)); // Nobody sees the wobble of what moves fast, but the average would wash out thin lines
#if AMOUNT
				// Keep the pure temporal EMA in result.r (fed back to history & read by backdrop matte),
				// and store the focal-plane-safe resolved DoF CoC in result.g (written back to DOFMerge.a).
				// Averaging near (<0.5) with in-focus (0.5) or far (>0.5) cancels blur toward 0.5 and leaves
				// sharp unblurred outlines around foreground silhouettes; resolve to near (low) or background (high)
				// using the temporally-stable foreground coverage t_fg whenever the near side actually blurs.
				const float avg = blended.a;
				float resolved = avg;
				if (dof_scale > 0.0 && low.a < 0.495 && high.a >= 0.495 && (high.a - low.a) > 0.02)
				{
					const float near_mix = dot(DOFLevels(DOFVariance(DOFRadius(low.a), dof_scale)), 1.0);
					const float snap_w = smoothstep(0.05, 0.35, near_mix);
					if (snap_w > 0.0)
					{
						const float t_fg = saturate((high.a - avg) / max(high.a - low.a, 1e-4));
						const float target = (t_fg >= 0.25) ? low.a : high.a;
						resolved = lerp(avg, target, snap_w);
					}
				}
				result = float4(avg, resolved, 0.0, avg);
#else
				result = blended;
#endif
			}
		}
	}
	return result;
}

float4 steady_ps(float4 pos : SV_Position) : SV_Target0
{
	return Steady(pos.xy);
}

// The amount is in the alpha channel of the image; .r keeps the pure EMA history (also read by backdrop matte), .g keeps the focal-plane-safe DoF amount
float2 steady_amount_ps(float4 pos : SV_Position) : SV_Target0
{
	return Steady(pos.xy).rg;
}

float4 amount_back_ps(float4 pos : SV_Position) : SV_Target0
{
	return history.Load(int3(pos.xy, 0)).g;
}

// Mean of (output of DLSS - what it got) over 8 x 8 pixels, into a texture of an eighth of the size. See "output_ps"
Texture2D<float4> wide_lag : register(t7);
float4 lag_ps(float4 pos : SV_Position) : SV_Target0
{
	const float2 first = floor(pos.xy) * 8.0 + 1.0;
	float3 sum = 0.0;
	[unroll] for (int y = 0; y < 4; y++)
	[unroll] for (int x = 0; x < 4; x++)
	{
		const float2 uv = (first + 2.0 * float2(x, y)) / output_size;
		sum += FiniteColor(image.SampleLevel(smpl, uv, 0).rgb) - FiniteColor(history.SampleLevel(smpl, uv, 0).rgb);
	}
	return float4(sum / 16.0, 1.0);
}

// Writes the output of DLSS into the scene, and takes out what lags behind in it: fog that changed its brightness, and trails of what moved.
// Both are found by comparing it with the picture that DLSS got. But that is a single frame, moved by the jitter: on a railing bar or between two strands of hair
// it is another one in every frame, and whatever is limited to it starts to wobble again. So how strictly it is compared depends on the motion:
//  - Moving (or just uncovered): strictly, nobody sees the jitter there.
//  - Still: only what the jitter can't explain. It can't move the mean of 3x3 pixels, or anything beyond their range, by more than about the contrast of the place.
// With UPSCALE one pixel of what DLSS got covers several of the output. The means are taken over the same area of both, but what is finer than the scene's pixels can only be in the output:
// edges are never limited to what DLSS got, only smooth surfaces and what was just uncovered.
float4 output_ps(float4 pos : SV_Position) : SV_Target0
{
	uint ow, oh, iw, ih;
	image.GetDimensions(ow, oh);
	history.GetDimensions(iw, ih);
	const int2 maxO = max(int2(ow, oh) - 1, int2(0, 0));
	const int2 maxI = max(int2(iw, ih) - 1, int2(0, 0));
	const int2 px = clamp(int2(pos.xy), int2(0, 0), maxO);
#if UPSCALE
	const float2 center = pos.xy * scale + jitter; // Where this is in the picture that DLSS got
	const int2 hpx = clamp(int2(center), int2(0, 0), maxI);
#else
	const int2 hpx = (iw == ow && ih == oh)
		? px
		: clamp(int2((float2(px) + 0.5) * float2(iw, ih) / max(float2(ow, oh), float2(1.0, 1.0))), int2(0, 0), maxI);
#endif

	float3 dlaa = FiniteColor(image.Load(int3(px, 0)).rgb);
	const float m = saturate(scalar_mask.Load(int3(hpx, 0)));
	// Bit-exact early-outs for 3x3 min reductions:
	//  - uncovered = smoothstep(0.35, 0.60, min(m_3x3)): if center m <= 0.35, mAll is guaranteed <= 0.35 (uncovered == 0), skipping 8 full-res loads!
	//  - moving = smoothstep(>=0.25, ..., sqrt(min(speed2_3x3))): at native res, if center dot(v,v) <= 0.0625, speed2 is guaranteed <= 0.0625 (moving == 0), skipping 8 full-res loads!
	const bool needMaskMin = (m > 0.35);
#if UPSCALE
	const bool needMotionMin = true;
	float speed2 = 1e9;
#else
	const float2 vCenter = motion.Load(int3(hpx, 0));
	float speed2 = dot(vCenter, vCenter);
	const bool needMotionMin = (speed2 > 0.0625);
#endif

	// 3x3 moments of the scene before DLSS (t1), 3x3 mean + signed-bias coherence of its output (t0):
	//  - Fog-brightness lag (mo1 - m1) shifts all 9 pixels in the SAME direction (high dcCoh), on smooth walls and textured floors,
	//    whereas antialiasing of an edge shifts its two sides in opposite directions (low dcCoh).
	float3 mn = float3(1e9, 1e9, 1e9);
	float3 mx = float3(0.0, 0.0, 0.0);
	float3 omn = float3(1e9, 1e9, 1e9);
	float3 omx = float3(0.0, 0.0, 0.0);
	float3 m1 = 0.0;
	float3 m2 = 0.0;
	float3 mo1 = 0.0;
	float3 absDiffSum = 0.0;
	float mAll = m;
	[unroll] for (int dy = -1; dy <= 1; dy++)
	[unroll] for (int dx = -1; dx <= 1; dx++)
	{
		const int3 hq = int3(clamp(hpx + int2(dx, dy), int2(0, 0), maxI), 0);
		const float3 single = FiniteColor(history.Load(hq).rgb);
#if UPSCALE
		const float3 si = FiniteColor(history.SampleLevel(smpl, (center + float2(dx, dy)) / size, 0).rgb);
		const float3 so = FiniteColor(image.SampleLevel(smpl, (pos.xy + float2(dx, dy) / scale) / output_size, 0).rgb);
#else
		const float3 si = single;
		const float3 so = (dx == 0 && dy == 0) ? dlaa : FiniteColor(image.Load(int3(clamp(px + int2(dx, dy), int2(0, 0), maxO), 0)).rgb);
#endif
		if (needMotionMin)
		{
#if UPSCALE
			const float2 v = all(abs(hq.xy + 0.5 - center) < 1.0) ? motion.Load(hq) / sqrt(scale) : 65536.0; // Only the pixels right around it, the others are far away on the screen. Between those of the scene and those of the output
			speed2 = min(speed2, dot(v, v));
#else
			if (dx != 0 || dy != 0)
			{
				const float2 v = motion.Load(hq);
				speed2 = min(speed2, dot(v, v)); // The slowest: hair of a character that the camera follows stands still on the screen, even if the jitter shows the moving wall next to it
			}
#endif
		}
		if (needMaskMin && (dx != 0 || dy != 0))
			mAll = min(mAll, scalar_mask.Load(hq));
		mn = min(mn, single);
		mx = max(mx, single);
		omn = min(omn, so);
		omx = max(omx, so);
		m1 += si;
		m2 += si * si;
		mo1 += so;
		absDiffSum += abs(so - si);
	}
	m1 *= (1.0 / 9.0);
	mo1 *= (1.0 / 9.0);
	const float3 sigma = sqrt(max(m2 * (1.0 / 9.0) - m1 * m1, 0.0));
	const float3 meanAbsDiff = absDiffSum * (1.0 / 9.0);

	const float3 kLuma = float3(0.2126, 0.7152, 0.0722);
	const float lumaRef = max(dot(m1, kLuma), 0.15);
	const float edgeContrast = max(mx.r - mn.r, max(mx.g - mn.g, mx.b - mn.b));
	const float relContrast = edgeContrast / lumaRef;
	const float flatW = 1.0 - smoothstep(0.03, 0.12, relContrast);

	// How strictly to compare. A line thinner than a pixel is missing in some of the frames, but never in the output of DLSS: the larger contrast of both counts.
	// Thin edges need more motion than walls and floors: far down a corridor those move by only a pixel or two, and show the lag of the fog all the same
	const float3 contrast = max(mx - mn, omx - omn);
	const float edgeW = smoothstep(0.12, 0.40, max(contrast.r, max(contrast.g, contrast.b)) / lumaRef);
	const float moving = smoothstep(lerp(0.25, 1.0, edgeW), lerp(1.5, 4.0, edgeW), sqrt(speed2));
	// Only where all 3x3 pixels were uncovered. Through a gap of about a pixel, where two strands or bars meet, the jitter decides in every frame whether the background
	// is seen: that looks uncovered as well, also when nothing moves. Below 0.35 it is only a character nearby (see ComputeBiasMask), who may well stand still
	const float uncovered = smoothstep(0.35, 0.60, mAll);
	const float strict = max(moving, uncovered);

	const float3 rawDc = mo1 - m1;
	const float dcCoh = saturate(abs(dot(rawDc, kLuma)) / max(dot(meanAbsDiff, kLuma), 1e-5));
	const float notSilhouette = 1.0 - smoothstep(0.45, 0.90, relContrast);
	const float dcW = max(flatW, smoothstep(0.45, 0.80, dcCoh) * notSilhouette);

#if UPSCALE
	const float3 deadzone = 0.0012 + lerp(0.7, 0.15, strict) * contrast;
#else
	const float3 deadzone = 0.0012 + (1.0 - strict) * 0.7 * contrast;
#endif
	const float3 dc = sign(rawDc) * max(abs(rawDc) - deadzone, 0.0);
	// On leaves and other textured surfaces the mean of 3x3 pixels jumps with the jitter in every frame, and taking it out puts the wobble back in. The lag is smooth, so there it comes from a wide area
	const float textured = edgeW * (1.0 - uncovered);
	float3 wideDc = 0.0;
	[branch] if (textured * dcW > 1e-5)
	{
		float3 wide = 0.0;
		[unroll] for (int k = 0; k < 4; k++)
			wide += wide_lag.SampleLevel(smpl, (pos.xy / 8.0 + float2(k & 1 ? 1.0 : -1.0, k & 2 ? 1.0 : -1.0)) * 8.0 / output_size, 0).rgb * 0.25;
		wideDc = sign(wide) * max(abs(wide) - deadzone, 0.0);
	}
	dlaa = max(dlaa - lerp(dc * dcW, wideDc * dcW, textured), 0.0);

	// Variance-guided AABB clamp: wide on high-contrast edges, tight on flat/coherent fog & disoccluded wakes. While still, only what is far outside of the range is a trail
#if UPSCALE
	const float3 beyond = lerp(contrast, (mx - mn) * lerp(0.1, 0.5, textured), strict); // A trail has contrast too, but only in the output
	const float3 vlo = mn - beyond;
	const float3 vhi = mx + beyond;
#else
	const float gamma = lerp(1.60, 1.05, max(dcW, m));
	const float3 vlo = lerp(mn - contrast, max(mn, m1 - gamma * sigma), strict);
	const float3 vhi = lerp(mx + contrast, min(mx, m1 + gamma * sigma), strict);
#endif
	dlaa = clamp(dlaa, vlo, vhi);
	return float4(dlaa, 1.0);
}

// Dressing Room backdrop matte: extracts character coverage from scene depth + faded SteadyOutlines (temporally stabilized by DrawSteady!)
float4 backdrop_cov_ps(float4 pos : SV_Position) : SV_Target0
{
	const int3 p = Inside(pos.xy);
	const float d = depth_buffer.Load(p);
	float cov = (d < 0.99999) ? 1.0 : 0.0;
	[branch] if (cov < 0.5 && has_faded_lines > 0.5)
	{
		const float ld = outline_depth.Load(p);
		const bool written = (has_faded_lines > 1.5) ? (outline_stencil.Load(p).y != 0u) : (ld < 1.0);
		if (written && ld <= d)
			cov = saturate(outline_color.Load(p).a);
	}
	return float4(0.0, 0.0, 0.0, cov);
}

// Resolves anti-aliased DLAA foreground F over redirected menu backdrop B using stabilized coverage a,
// stripping the background sky color K sampled from the lowest-coverage texel in a 5x5 neighborhood in linear light.
// With UPSCALE the coverage has the smaller size of the scene.
float Coverage(int2 pixel, float2 picture_size)
{
#if UPSCALE
	return saturate(scalar_mask.SampleLevel(smpl, (pixel + 0.5) / picture_size, 0));
#else
	return saturate(scalar_mask.Load(int3(pixel, 0)));
#endif
}

float4 backdrop_resolve_ps(float4 pos : SV_Position) : SV_Target0
{
	uint iw, ih;
	image.GetDimensions(iw, ih);
	const int2 maxP = max(int2(iw, ih) - 1, int2(0, 0));
	const int2 px = clamp(int2(pos.xy), int2(0, 0), maxP);
	const float4 F = image.Load(int3(px, 0));
	const float4 B = history.Load(int3(px, 0));
	const float a = Coverage(px, float2(iw, ih));
#if UPSCALE
	uint cw, ch;
	scalar_mask.GetDimensions(cw, ch);
	const int2 neighbor = int2(round(float2(iw, ih) / float2(cw, ch)));
#else
	const int2 neighbor = 1;
#endif
	if (a >= 0.999) return F;
	if (a <= 0.001) return B;
	float minA = a;
	float3 K = F.rgb;
	[unroll] for (int dy = -2; dy <= 2; dy++)
	[unroll] for (int dx = -2; dx <= 2; dx++)
	{
		const int2 q = clamp(px + int2(dx, dy) * neighbor, int2(0, 0), maxP);
		const float qa = Coverage(q, float2(iw, ih));
		if (qa < minA)
		{
			minA = qa;
			K = image.Load(int3(q, 0)).rgb;
		}
	}
	const float3 fLin = pow(max(F.rgb, 0.0), 2.2);
	const float3 bLin = pow(max(B.rgb, 0.0), 2.2);
	const float3 kLin = pow(max(K, 0.0), 2.2);
	const float3 outLin = max(fLin - (1.0 - a) * kLin, 0.0) + (1.0 - a) * bLin;
	return float4(pow(max(outLin, 0.0), 1.0 / 2.2), F.a);
}

// Multiplies HDR highlight sidecar by stabilized character coverage a (uses ZERO / SRC_ALPHA blend)
float4 backdrop_hdr_ps(float4 pos : SV_Position) : SV_Target0
{
	uint iw, ih;
	image.GetDimensions(iw, ih); // Still bound, and of the size of the target
	return float4(0.0, 0.0, 0.0, Coverage(int2(pos.xy), float2(iw, ih)));
}
